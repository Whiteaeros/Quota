// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// See stats_dashboard.h. Everything here runs on the render thread but DashboardNoteFactoryDay and what
// RefreshDataHook calls, which is the game's main thread. What the two tell each other is under g_handover.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <fcntl.h>
#include <io.h>
#include <math.h>
#include <initializer_list>
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "stats_dashboard.h"
#include "do_job_tickets.h"
#include "heat_history.h"
#include "history_persistence.h"
#include "mine_history.h"
#include "panel_families.h"
#include "station_history.h"
#include "stats_features.h"
#include "stats_localization.h"
#include "stats_module.h"
#include "stats_wrap.h"
#include "stats_render.h"
#include "stats_perf.h"
#include "stats_sample_range.h"
#include "tsm_abi.h"
#include "water_history.h"

// Of the 2026-11-24 build. verify_rvas.py holds each against the game's file.
#define DB_FRAME_CHECK      0x34AD73 // kFrameEnd begins here
#define DB_FRAME_ENDDRAW    0x34AD86 // FF 15 rel32 -> DB_ENDDRAW_IAT
#define DB_ENDDRAW_IAT      0x8B1998 // C3D_PANEL2D::EndDraw
#define DB_REFRESH_IAT      0x8B1DF8 // C3D_INPUT::RefreshData
#define DB_REFRESH_CHECK    0x11D957 // the main loop's call of it, with the input object
#define DB_GETSOLID_IAT     0x8B1908 // C3D_INPUT::GetMouseSolid
#define DB_INPUT            0xA9EC50 // the one C3D_INPUT of the game
#define DB_GAME             0xA1EF20 // the game object
#define DB_G_INTERFACE      0xFFC    // byte: 0 while the interface is switched off, and the frame then ends early
#define DB_INTERFACE_CHECK  0x3378B6 // the game asks it there
#define DB_G_SIDEBAR        0xC6F0   // void*: open sidebar panel; panel+1 == "system" when System menu is open
#define DB_SIDEBAR_NAME_CHECK 0x32C984 // lea r11, "system" (0x8BE7FC)
#define DB_SIDEBAR_STORE_CHECK 0x32C9C8 // mov [r14+0xC6F0], rcx
#define DB_SIDEBAR_NAME     0x8BE7FC // "system\0"
#define DB_MENU_ACTIVE      0x9DDC75 // byte: non-zero when main/fullscreen Save/Load menu is active
#define DB_MENU_ACTIVE_CHECK 0x11DB42 // cmp [rip+...], r14b
#define DB_IN_GAME          0x9DEC98 // byte: zero when not in a loaded game
#define DB_IN_GAME_CHECK    0x11D8C2 // cmp [rip+...], r14b
#define DB_G_HOVER_TEXT     0xD640   // wchar_t[]: what is printed at the cursor (0x34AE93); emptied at 0x32C6E0
#define DB_G_HOVER_BUILDING 0xF648   // what is drawn at the cursor (0x34B1F1); cleared at 0x33788D
#define DB_HOVER_TEXT_CHECK 0x34AE93
#define DB_HOVER_BUILDING_CHECK 0x34B1F1
#define DB_CAMERA           0xA33D50 // the C3D_CAMERA of the 3D view
#define DB_CAMERA_CHECK     0x3A3B75 // "move camera to time-lapse camera position", what kCameraMove is
#define DB_SETPOSITION_IAT  0x8B1550 // C3D_CAMERA::ViewSetPosition
#define DB_SETLOOKAT_IAT    0x8B1548 // C3D_CAMERA::ViewSetLookAt
#define DB_CALCULATE_IAT    0x8B1538 // C3D_CAMERA::CalculateView
// C3DDLL64's own objects; the exported getters say so, and are compared before anything is written.
#define DB_I_PRESSED        0x100    // by DirectInput key code; +0x000 is held, +0x200 let go
#define DB_I_BUTTONS        0x300    // eight times held and pressed: left, right, middle, ...
#define DB_I_WHEEL          0x330    // of this frame
#define DB_C_POSITION       0x80
#define DB_C_FRONT          0xB0

#define DB_BUTTONS          8
#define DB_KEY_ESCAPE       0x01
#define DB_REFRESH_MS       1500
#define DB_BUSY_RETRY_MS    500
#define DB_SIGHT_MS         250 // without a frame for longer, the window is not on the screen
#define DB_ROWS             2048
#define DB_COLUMNS          7
#define DB_CELL             48
#define DB_DETAIL           560
#define DB_FACTORY_DAYS     30
#define DB_FACTORIES        STATS_RENDER_FACTORY_CAPACITY
#define DB_HITS             256
#define DB_MUTED            512
#define DB_ID_CAPACITY      32
#define DB_TIP_LINES        24
#define DB_TIP_WIDTH        160
#define DB_LINE             1024 // of the drill-down

// Where this window draws its lines. They are its own, not the game's.
#define DB_RECENT_DAYS      7      // calendar days back from today

namespace Dash
{
typedef void (*t_EndDraw)(void*);
typedef void (*t_RefreshData)(void*, void*, void*);
typedef void* (*t_GetMouseSolid)(void*, float*);
typedef void (*t_SetVector)(void*, const float*);
typedef void (*t_CalculateView)(void*, void*, void*);

const TsmHost* g_host;
unsigned char* g_exeBase;
DashboardConfig g_config;
volatile LONG g_state;       // 1 installed, 0 off, -1 refused or stood down
bool g_inputHooked;          // clicks over the window are taken from the game
bool g_hoverKnown;           // what the game draws at the cursor can be kept back
bool g_interfaceKnown;       // whether the interface is switched off can be read
bool g_systemMenuKnown;      // whether WRSR's System sidebar panel is open can be read
bool g_menuActiveKnown;      // whether WRSR's fullscreen menu is active can be read
bool g_inGameKnown;          // whether a game is currently loaded can be read
bool g_cameraKnown;
t_RefreshData g_refreshData;
t_GetMouseSolid g_getMouseSolid;
DashboardDrillDown g_drillDown;
DashboardTownLookup g_town;
DashboardEmptyTargets g_targets;
DashboardWaterConsumers g_consumers;
DashboardWaterHistory g_waterHistory;
ULONGLONG (WINAPI *g_clock)(void) = GetTickCount64;

// The window.
bool g_open;
int g_tab;
int g_page;
// A filter belongs to its tab, not to a page. Test it before reserving a row so that
// a busy tab cannot crowd out the smaller groups. The two water plant types share a chip.
struct Filter { StatsTextId label, type; };
const Filter kFilters[DASHBOARD_TABS][8] = {
    { { STATS_TEXT_DASH_FILTER_ALL }, { STATS_TEXT_DASH_FILTER_CRITICAL }, { STATS_TEXT_DASH_FILTER_WARNING },
      { STATS_TEXT_DASH_FILTER_MUTED } },
    { { STATS_TEXT_DASH_FILTER_ALL }, { STATS_TEXT_DASH_FILTER_ROAD, STATS_TEXT_DASH_TYPE_OFFICE },
      { STATS_TEXT_DASH_FILTER_RAIL, STATS_TEXT_DASH_TYPE_RAIL_OFFICE }, { STATS_TEXT_DASH_FILTER_CO, STATS_TEXT_DASH_TYPE_CONSTRUCTION },
      { STATS_TEXT_DASH_FILTER_TECH, STATS_TEXT_DASH_TYPE_TECHNICAL } },
    { { STATS_TEXT_DASH_FILTER_ALL }, { STATS_TEXT_DASH_FILTER_FACTORIES, STATS_TEXT_DASH_TYPE_FACTORY },
      { STATS_TEXT_DASH_FILTER_MINES, STATS_TEXT_DASH_TYPE_MINE }, { STATS_TEXT_DASH_FILTER_POWER, STATS_TEXT_DASH_TYPE_POWER },
      { STATS_TEXT_DASH_FILTER_HEAT, STATS_TEXT_DASH_TYPE_HEAT }, { STATS_TEXT_DASH_FILTER_WATER, STATS_TEXT_DASH_TYPE_WATER },
      { STATS_TEXT_DASH_FILTER_TOTALS } },
    { { STATS_TEXT_DASH_FILTER_TRASH, STATS_TEXT_DASH_TYPE_STAND }, { STATS_TEXT_DASH_FILTER_WATER, STATS_TEXT_DASH_CONSUMER },
      { STATS_TEXT_DASH_FILTER_SHOPS, STATS_TEXT_DASH_TYPE_SHOP }, { STATS_TEXT_DASH_FILTER_SERVICES, STATS_TEXT_DASH_TYPE_SERVICE },
      { STATS_TEXT_DASH_FILTER_STATIONS, STATS_TEXT_DASH_TYPE_STATION } }
};
const int kFilterCount[DASHBOARD_TABS] = { 4, 5, 7, 5, 0 };
int g_filter[DASHBOARD_TABS];
bool Civic(StatsTextId type) { return g_tab == DASHBOARD_TAB_CIVIC && kFilters[g_tab][g_filter[g_tab]].type == type; }
bool Totals() { return kFilters[g_tab][g_filter[g_tab]].label == STATS_TEXT_DASH_FILTER_TOTALS; }
int g_sortColumn[DASHBOARD_TABS]; // -1: worst first
bool g_sortUp[DASHBOARD_TABS];
void* g_focus;                    // the row to keep in the light, and to turn to once
bool g_focusPending;
void* g_detail;                   // the drill-down is open for this one
float g_x, g_y, g_width, g_height; // on the screen, in pixels
bool g_placed;
bool g_drawn;                     // the four above are what is on the screen
bool g_dragging;
float g_dragX, g_dragY;
enum HitKind { HIT_TITLE, HIT_CLOSE, HIT_TAB, HIT_FILTER, HIT_SORT, HIT_ROW, HIT_MUTE, HIT_DETAIL_ROW, HIT_JOBS, HIT_BACK, HIT_PREVIOUS, HIT_NEXT, HIT_STEP, HIT_SAVE, HIT_RESET };
struct Destination { int x, z; char definition[LANE_DEFINITION_CAPACITY]; };
struct Hit { float x, y, width, height; HitKind kind; int value; void* building; long long loadState; Destination destination; };
Hit g_hits[DB_HITS]; // what was drawn last, which is what somebody clicked on
int g_hitCount;

// What was asked for since the last frame, as the render thread took it over.
struct MousePoint { bool valid; float x, y; };
MousePoint g_left;                 // last movement of our press, up to and including release
bool g_escape, g_clicked, g_leftHeld;
float g_clickX, g_clickY, g_wheel;
int g_hotkeyCode;                 // DirectInput's for g_config.hotkey
bool g_hotkeyWasDown;             // when the input object is not ours to read
bool g_keyTold[2];                // in the log: that the key closed the window, and opened it

// The game reads its devices on its main thread and draws on another, and may read more than once between
// two frames. Only what is here is seen by both, and only under the lock, which is never held while drawing.
SRWLOCK g_handover = SRWLOCK_INIT;
ULONGLONG g_lastFrameMs;          // 0 before the first
DWORD g_drawThread;
struct Sight { bool there; float x, y, width, height; };
Sight g_sight;                    // the window as the last frame left it on the screen
MousePoint g_mouse;               // latest sample; a frame need not have a fresh look at the devices
struct Asked { bool lost, toggle, escape, clicked; float x, y, wheel; MousePoint left; };
Asked g_asked;                    // for the next frame; `lost`: the window was out of sight in between
struct Button { bool held, ours; };
Button g_buttons[DB_BUTTONS];
bool g_escapeOurs;
bool g_menuClosed;                // system/fullscreen menu opened since last draw: close on next frame
bool g_inputTold;                 // in the log

bool Readable(const void* pointer, size_t size) { return g_host && g_host->readablePtr(pointer, size) != 0; }

#include "dashboard_native.h"

void Close()
{
    g_open = g_dragging = g_drawn = false;
    g_detail = g_focus = NULL;
    g_focusPending = false;
}

void Show(int tab)
{
    g_open = true;
    g_drawn = false;
    g_dragging = false;
    g_tab = tab >= 0 && tab < DASHBOARD_TABS ? tab : DASHBOARD_TAB_ALERTS;
    g_page = 0;
    g_detail = g_focus = NULL;
    g_focusPending = false;
}

void StandDown(const char* where)
{
    // On either thread, so what is the other's stays as it is. Nothing looks at it any more.
    if (InterlockedExchange(&g_state, -1) == -1) return;
    g_host->log("stats DASHBOARD stood down after a fault in %s; the building panels go on", where);
}

bool Running() { return InterlockedCompareExchange(&g_state, 0, 0) > 0; }

// --- What a factory did on its last days -----------------------------------------------------------
// Written by the reporter thread. A slot is taken once and kept for the process, so that a reader
// never sees one freed.
struct FactoryDays
{
    volatile LONG sequence;
    long long loadState;
    int logicalId;
    int generation;
    int count;
    char definition[64];
    int first;
    StatsRenderDailyFrame days[DB_FACTORY_DAYS]; // ring; first is the oldest
};
FactoryDays* volatile g_factoryDays[DB_FACTORIES];
int g_factorySlots;

void NoteFactoryDay(long long loadState, int logicalId, int generation, const char* definition, const StatsRenderDailyFrame* day)
{
    FactoryDays* slot = NULL;
    FactoryDays* stale = NULL;
    for (int i = 0; i < g_factorySlots && !slot; ++i)
    {
        FactoryDays* at = g_factoryDays[i];
        if (at->loadState == loadState && at->logicalId == logicalId) slot = at;
        else if (at->loadState != loadState && !stale) stale = at;
    }
    if (!slot) slot = stale;
    if (!slot)
    {
        if (g_factorySlots >= DB_FACTORIES) return;
        slot = (FactoryDays*)calloc(1, sizeof(FactoryDays));
        if (!slot) return;
        MemoryBarrier();
        g_factoryDays[g_factorySlots++] = slot;
    }
    const long long ordinal = (long long)day->year * 365 + day->day;
    InterlockedIncrement(&slot->sequence);
    MemoryBarrier();
    if (slot->loadState != loadState || slot->logicalId != logicalId || slot->generation != generation) slot->first = slot->count = 0;
    slot->loadState = loadState;
    slot->logicalId = logicalId;
    slot->generation = generation;
    strncpy_s(slot->definition, sizeof(slot->definition), definition ? definition : "", _TRUNCATE);
    const int newest = (slot->first + slot->count + DB_FACTORY_DAYS - 1) % DB_FACTORY_DAYS;
    if (!slot->count || (long long)slot->days[newest].year * 365 + slot->days[newest].day < ordinal)
    {
        slot->days[(slot->first + slot->count) % DB_FACTORY_DAYS] = *day;
        if (slot->count == DB_FACTORY_DAYS)
            slot->first = (slot->first + 1) % DB_FACTORY_DAYS;
        else ++slot->count;
    }
    MemoryBarrier();
    InterlockedIncrement(&slot->sequence);
}

// 1: found, 0: no day yet, -1: it is being written.
int CopyFactoryDays(const StatsRenderFactoryRef* factory, FactoryDays* out)
{
    for (int i = 0; i < DB_FACTORIES; ++i)
    {
        FactoryDays* slot = g_factoryDays[i];
        if (!slot) return 0;
        if (slot->logicalId != factory->logicalId || slot->loadState != factory->loadState) continue;
        for (int attempt = 0; attempt < 64; ++attempt)
        {
            const LONG before = InterlockedCompareExchange(&slot->sequence, 0, 0);
            if (before & 1) { YieldProcessor(); continue; }
            // Keep the seqlock around both the ring indices and the selected
            // frames. Only Production needs a month of input/output records.
            memcpy(out, slot, offsetof(FactoryDays, days));
            const int count = out->count, first = out->first;
            if (count >= 0 && count <= DB_FACTORY_DAYS && first >= 0 && first < DB_FACTORY_DAYS)
            {
                const int limit = g_tab == DASHBOARD_TAB_PRODUCTION ? DB_FACTORY_DAYS : DB_RECENT_DAYS;
                out->count = (std::min)(count, limit);
                out->first = (first + count - out->count) % DB_FACTORY_DAYS;
                const int head = (std::min)(out->count, DB_FACTORY_DAYS - out->first);
                memcpy(out->days + out->first, slot->days + out->first, head * sizeof(*out->days));
                if (head < out->count) memcpy(out->days, slot->days, (out->count - head) * sizeof(*out->days));
            }
            else out->count = -1;
            MemoryBarrier();
            if (before != InterlockedCompareExchange(&slot->sequence, 0, 0)) continue;
            out->definition[sizeof(out->definition) - 1] = 0;
            if (out->count < 0 || out->count > DB_FACTORY_DAYS) return 0;
            return out->logicalId == factory->logicalId && out->loadState == factory->loadState &&
                   out->generation == factory->generation ? 1 : 0;
        }
        return -1;
    }
    return 0;
}

// --- The rows ---------------------------------------------------------------------------------------
enum Tone { TONE_PLAIN = 0, TONE_WARNING, TONE_CRITICAL, TONE_MUTED };

// At most the last week plus today. Merge by calendar date, not position: a
// gap at one stand must not shift every other stand's observations by one day.
struct Point { int year, day; double a, b; };
struct Trend
{
    int count;
    StatsTextId label;
    int unit;
    Point points[DB_RECENT_DAYS + 1];
    void Add(int year, int day, double a, double b = -1)
    {
        if (!_finite(a) || !_finite(b) || a < 0 || day < 0 || day >= 365 || year < 0) return;
        int i = 0;
        while (i < count && (points[i].year < year || (points[i].year == year && points[i].day < day))) ++i;
        if (i < count && points[i].year == year && points[i].day == day)
        {
            points[i].a += a;
            if (b >= 0) points[i].b += b;
            return;
        }
        if (count == DB_RECENT_DAYS + 1)
        {
            if (!i) return;
            memmove(points, points + 1, --count * sizeof(Point));
            --i;
        }
        memmove(points + i + 1, points + i, (count - i) * sizeof(Point));
        points[i] = { year, day, a, b };
        ++count;
    }
};
struct Row
{
    void* building;
    char id[DB_ID_CAPACITY];
    int vehicleFamily; // positive only for road and rail distribution offices and technical services
    float weight; // worst first
    wchar_t name[128], town[128];
    StatsTextId type;
    Trend trend;
    wchar_t cells[DB_COLUMNS][DB_CELL]; // of the columns after the building's
    unsigned char tones[DB_COLUMNS];
    float keys[DB_COLUMNS];
    wchar_t detail[DB_DETAIL];
    wchar_t summary[160]; // primary product of the row under the cursor
};

struct Table
{
    long long loadState; // whose rows these are; 0 when there are none
    int tab, filter;
    int count, critical, muted;
    int dropped; // rows there was no place for
    void* focus; // last selection looked up in these rows
    const Row* selected;
    // Of the container stands of the republic.
    double generated, collected; // t per workday
    int stands, measured, overflowing;
    Trend trash;
    Row* rows;
    unsigned short* order;
};
Table g_tables[2];
int g_shown;            // which of the two is on the screen
ULONGLONG g_builtAt, g_retryAt;
bool g_dirty = true;
DashboardContext g_context; // of the rows, the hits, the focus and the drill-down; load state 0 while there is none
bool g_settled;

// Per-republic muted building IDs, saved under <baseDir>\stats\<lineage-or-folder>\muted_alerts.txt.
char g_muted[DB_MUTED][DB_ID_CAPACITY];
int g_mutedCount;

bool ValidMuteId(const char* id)
{
    if (!id || !id[0]) return false;
    size_t n = 0;
    for (; id[n]; ++n)
    {
        const unsigned char c = (unsigned char)id[n];
        if (n + 1 >= DB_ID_CAPACITY || c < 33 || c > 126) return false;
    }
    return n > 0;
}

int FindMuted(const char* id)
{
    if (!id || !id[0]) return -1;
    for (int i = 0; i < g_mutedCount; ++i)
        if (strcmp(g_muted[i], id) == 0) return i;
    return -1;
}

bool IsMuted(const char* id) { return FindMuted(id) >= 0; }

bool ResolveMuteFolder(char (&resolved)[HISTORY_PERSISTENCE_FOLDER_CAPACITY])
{
    resolved[0] = 0;
    if (!g_host || !g_host->baseDir || !g_host->baseDir[0] ||
        !HistoryPersistenceSafeComponent(g_context.folder, HISTORY_PERSISTENCE_FOLDER_CAPACITY))
        return false;
    char current[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
    strcpy_s(current, sizeof(current), g_context.folder);
    char visited[8][HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
    for (int depth = 0; depth < 8; ++depth)
    {
        for (int prior = 0; prior < depth; ++prior)
            if (_stricmp(visited[prior], current) == 0)
            {
                strcpy_s(resolved, sizeof(resolved), g_context.folder);
                return true;
            }
        strcpy_s(visited[depth], sizeof(visited[depth]), current);
        char path[MAX_PATH];
        if (_snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\stats\\%s\\factory_lineage.v1",
                        g_host->baseDir, current) < 0)
        {
            strcpy_s(resolved, sizeof(resolved), g_context.folder);
            return true;
        }
        HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE)
        {
            const DWORD error = GetLastError();
            strcpy_s(resolved, sizeof(resolved),
                     (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                     ? current : g_context.folder);
            return true;
        }
        char content[HISTORY_PERSISTENCE_FOLDER_CAPACITY + 16] = {};
        DWORD read = 0;
        const bool ok = ReadFile(file, content, sizeof(content) - 1, &read, NULL) != 0;
        CloseHandle(file);
        static const char prefix[] = "FACTLINE1\n";
        if (!ok || read <= sizeof(prefix) - 1 ||
            memcmp(content, prefix, sizeof(prefix) - 1) != 0)
        {
            strcpy_s(resolved, sizeof(resolved), g_context.folder);
            return true;
        }
        size_t length = read - (sizeof(prefix) - 1);
        while (length && (content[sizeof(prefix) - 1 + length - 1] == '\r' ||
                          content[sizeof(prefix) - 1 + length - 1] == '\n'))
            --length;
        if (!length || length >= sizeof(current))
        {
            strcpy_s(resolved, sizeof(resolved), g_context.folder);
            return true;
        }
        char next[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
        memcpy(next, content + sizeof(prefix) - 1, length);
        next[length] = 0;
        if (!HistoryPersistenceSafeComponent(next, sizeof(next)))
        {
            strcpy_s(resolved, sizeof(resolved), g_context.folder);
            return true;
        }
        strcpy_s(current, sizeof(current), next);
    }
    strcpy_s(resolved, sizeof(resolved), g_context.folder);
    return true;
}

bool MuteFilePathForFolder(const char* folder, char (&out)[MAX_PATH], bool createDirs)
{
    if (!g_host || !g_host->baseDir || !g_host->baseDir[0] ||
        !HistoryPersistenceSafeComponent(folder, HISTORY_PERSISTENCE_FOLDER_CAPACITY))
        return false;
    if (createDirs)
    {
        char dir[MAX_PATH];
        if (_snprintf_s(dir, MAX_PATH, _TRUNCATE, "%s\\stats", g_host->baseDir) < 0) return false;
        CreateDirectoryA(dir, NULL);
        if (_snprintf_s(dir, MAX_PATH, _TRUNCATE, "%s\\stats\\%s", g_host->baseDir, folder) < 0) return false;
        CreateDirectoryA(dir, NULL);
    }
    return _snprintf_s(out, MAX_PATH, _TRUNCATE, "%s\\stats\\%s\\muted_alerts.txt", g_host->baseDir, folder) >= 0;
}

void LoadMuted()
{
    g_mutedCount = 0;
    char resolved[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
    if (!ResolveMuteFolder(resolved)) return;
    char path[MAX_PATH];
    FILE* file = NULL;
    bool resolvedMissing = false;
    if (MuteFilePathForFolder(resolved, path, false))
    {
        if (fopen_s(&file, path, "rb") || !file)
        {
            file = NULL;
            resolvedMissing = GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES;
        }
    }
    if (!file && resolvedMissing && _stricmp(resolved, g_context.folder) != 0 &&
        MuteFilePathForFolder(g_context.folder, path, false))
    {
        if (fopen_s(&file, path, "rb")) file = NULL;
    }
    if (!file) return;
    char line[256];
    bool skipRest = false, firstLine = true;
    while (fgets(line, sizeof(line), file))
    {
        const size_t len = strlen(line);
        const bool hasNewline = len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r');
        if (skipRest)
        {
            if (hasNewline) skipRest = false;
            continue;
        }
        if (!hasNewline && !feof(file))
        {
            skipRest = true;
            firstLine = false;
            continue;
        }
        char* s = line;
        if (firstLine && len >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
            s += 3;
        firstLine = false;
        size_t end = strlen(s);
        while (end > 0 && (s[end - 1] == '\r' || s[end - 1] == '\n' || s[end - 1] == ' ' || s[end - 1] == '\t'))
            s[--end] = 0;
        while (*s == ' ' || *s == '\t') ++s;
        if (!ValidMuteId(s)) continue;
        if (g_mutedCount < DB_MUTED && FindMuted(s) < 0)
            strcpy_s(g_muted[g_mutedCount++], DB_ID_CAPACITY, s);
    }
    fclose(file);
}

void SaveMuted()
{
    char resolved[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
    if (!ResolveMuteFolder(resolved)) return;
    char path[MAX_PATH];
    if (!g_mutedCount)
    {
        if (MuteFilePathForFolder(resolved, path, false)) DeleteFileA(path);
        if (_stricmp(resolved, g_context.folder) != 0 &&
            MuteFilePathForFolder(g_context.folder, path, false))
            DeleteFileA(path);
        return;
    }
    if (!MuteFilePathForFolder(resolved, path, true)) return;
    char temp[MAX_PATH];
    if (_snprintf_s(temp, MAX_PATH, _TRUNCATE, "%s.%lu.tmp", path, GetCurrentProcessId()) < 0) return;
    FILE* file = NULL;
    if (fopen_s(&file, temp, "wb") || !file) return;
    for (int i = 0; i < g_mutedCount; ++i) fprintf(file, "%s\r\n", g_muted[i]);
    bool ok = !ferror(file);
    if (fclose(file)) ok = false;
    if (!ok || !MoveFileExA(temp, path, MOVEFILE_REPLACE_EXISTING))
    {
        DeleteFileA(temp);
        return;
    }
    if (_stricmp(resolved, g_context.folder) != 0 &&
        MuteFilePathForFolder(g_context.folder, path, false))
        DeleteFileA(path);
}

void ToggleMute(const char* id)
{
    if (!ValidMuteId(id)) return;
    const int index = FindMuted(id);
    if (index >= 0)
    {
        if (index + 1 < g_mutedCount)
            memmove(g_muted[index], g_muted[index + 1], (size_t)(g_mutedCount - index - 1) * DB_ID_CAPACITY);
        --g_mutedCount;
    }
    else if (g_mutedCount < DB_MUTED)
        strcpy_s(g_muted[g_mutedCount++], DB_ID_CAPACITY, id);
    else return;
    SaveMuted();
}

// One row in the making. Text goes into fixed buffers and is cut, never overrun.
struct Number
{
    wchar_t text[24];
    explicit Number(double value, int decimals = -1)
    {
        if (!_finite(value)) { wcscpy_s(text, 24, L"-"); return; }
        if (decimals < 0)
        {
            // Two figures of what is small, and no decimals on what is large.
            decimals = value >= 99.95 ? 0 : 1;
            for (double unit = 1.0; value > 0.0 && value < unit && decimals < 5; unit /= 10.0) ++decimals;
        }
        if (_snwprintf_s(text, 24, _TRUNCATE, L"%.*f", decimals, value) < 0) wcscpy_s(text, 24, L"-");
    }
    operator const wchar_t*() const { return text; }
};
struct Percent
{
    wchar_t text[16];
    explicit Percent(double share)
    {
        if (!_finite(share)) wcscpy_s(text, 16, L"-");
        else if (share > 0.0 && share < 0.01) wcscpy_s(text, 16, L"<1");
        else _snwprintf_s(text, 16, _TRUNCATE, L"%.0f", share * 100.0);
    }
    operator const wchar_t*() const { return text; }
};

// A rounded 2.0 below 2.0 is hard to explain. Retain ordinary rounding except
// right at a strict cutoff, where the value is better stated as "<2".
struct Below : Number
{
    Below(double value, int cutoff, int decimals = 1) : Number(value, decimals)
    {
        if (value >= cutoff - (decimals == 2 ? 0.005 : 0.05)) _snwprintf_s(text, 24, _TRUNCATE, L"<%d", cutoff);
    }
};

// Shares in the daily records are floats. Compare in the same precision so that
// e.g. a recorded 90% is not just below a configured 90% when promoted to double.
bool AtLeastPct(double share, int pct) { return (float)share >= pct / 100.0f; }

struct Building
{
    void* building;
    StatsTextId type;
    // Borrowed from this one snapshot until its rows have been added. Don't
    // resolve live names for every healthy building on the Alerts tab.
    const char *definition, *id, *product;
    int year, day; // of its newest day in the window, or -1
    int days;      // of its days in the window
    Trend trend;
    mutable const Row* labels; // first row from this snapshot, if any
};

Table* g_build;
wchar_t g_line[512];

void Line(Row* row, const wchar_t* text)
{
    if (!row || !text[0]) return;
    if (row->detail[0]) wcsncat_s(row->detail, DB_DETAIL, L"\n", _TRUNCATE);
    wcsncat_s(row->detail, DB_DETAIL, text, _TRUNCATE);
}
void Line(Row* row, StatsTextId text, const wchar_t* a = L"", const wchar_t* b = L"", const wchar_t* c = L"")
{
    StatsFormat(g_line, 512, text, a, b, c);
    Line(row, g_line);
}
void Cell(Row* row, int column, const wchar_t* text, double key, Tone tone = TONE_PLAIN)
{
    if (!row) return;
    wcsncpy_s(row->cells[column], DB_CELL, text, _TRUNCATE);
    row->keys[column] = _finite(key) ? (float)key : -1.0f;
    row->tones[column] = (unsigned char)tone;
}
void NoCell(Row* row, int column) { Cell(row, column, L"-", -1.0, TONE_MUTED); }

// A collector's last complete day can outlive the building. Index the game's list once per
// refresh, not once per row. These links are slot numbers, never owners of game objects. As in
// ValidBuildingList in stats.cpp, accept at most 8 MiB of pointers; touch one link per entry.
#define DB_B_NAME       0x114 // inline UTF-16, see ../verify_rvas.py
#define DB_B_COMPLETION 0x604
int g_firstSlot[65536], g_nextSlot[1024 * 1024];
void** g_indexed;

unsigned Bucket(const void* building)
{
    return ((unsigned)((ULONG_PTR)building >> 4) * 2654435761u) >> 16;
}

__declspec(noinline) void** ReadBuildings()
{
    unsigned char* game = g_exeBase + DB_GAME;
    if (!StatsSampleRange(game + g_config.buildingsBeginOffset, sizeof(void*)) ||
        !StatsSampleRange(game + g_config.buildingsEndOffset, sizeof(void*))) return NULL;
    void** begin = *(void***)(game + g_config.buildingsBeginOffset);
    void** end = *(void***)(game + g_config.buildingsEndOffset);
    const size_t bytes = (ULONG_PTR)end - (ULONG_PTR)begin;
    if (!begin || !bytes || bytes % sizeof(void*) || bytes / sizeof(void*) > sizeof(g_nextSlot) / sizeof(g_nextSlot[0]) ||
        !StatsSampleRange(begin, bytes)) return NULL;
    memset(g_firstSlot, -1, sizeof(g_firstSlot));
    for (int i = 0; i < (int)(bytes / sizeof(void*)); ++i)
    {
        if (!begin[i]) continue;
        const unsigned bucket = Bucket(begin[i]);
        g_nextSlot[i] = g_firstSlot[bucket];
        g_firstSlot[bucket] = i;
    }
    return begin;
}

__declspec(noinline) void IndexBuildings()
{
    __try { g_indexed = ReadBuildings(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_indexed = NULL; }
}

__declspec(noinline) bool ReadListed(const void* building)
{
    if (!g_indexed || !building) return false;
    unsigned char* game = g_exeBase + DB_GAME;
    // Also for the drill-down between refreshes: recheck the vector and the actual slot.
    if (*(void***)(game + g_config.buildingsBeginOffset) != g_indexed) return false;
    const size_t bytes = *(ULONG_PTR*)(game + g_config.buildingsEndOffset) - (ULONG_PTR)g_indexed;
    if (bytes % sizeof(void*) || bytes / sizeof(void*) > sizeof(g_nextSlot) / sizeof(g_nextSlot[0])) return false;
    for (int i = g_firstSlot[Bucket(building)]; i >= 0; i = g_nextSlot[i])
        if ((size_t)i < bytes / sizeof(void*) && g_indexed[i] == building) return true;
    return false;
}

__declspec(noinline) bool Listed(const void* building)
{
    __try { return ReadListed(building); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

__declspec(noinline) bool ReadEligibility(const unsigned char* at)
{
    if (!StatsSampleRange(at, PF_B_DEMOLISHED + 1) || at[PF_B_DEMOLISHED]) return false;
    const float completion = *(const float*)(at + DB_B_COMPLETION);
    return _finite(completion) && (!g_config.hideConstruction || completion >= 1.0f);
}

// Listed rechecks the live slot. Guard the reads themselves with SEH: a
// per-row VirtualQuery would neither pin that slot nor prevent a race.
__declspec(noinline) bool Eligible(const void* building)
{
    __try
    {
        if (!Listed(building)) return false;
        return ReadEligibility((const unsigned char*)building);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The game's own title and rename dialog both disregard the generated "Building " prefix.
// Do not let a missing terminator, a line break or a half-written name spill into another line.
template<size_t N> bool CustomName(const void* building, wchar_t (&out)[N])
{
    wchar_t name[128];
    __try
    {
        const unsigned char* field = (const unsigned char*)building + DB_B_NAME;
        if ((ULONG_PTR)building < 65536) return false;
        memcpy(name, field, sizeof(name));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!wcsncmp(name, L"Building ", 9)) return false;
    size_t used = 0;
    for (size_t i = 0; i < sizeof(name) / sizeof(name[0]); ++i)
    {
        const wchar_t c = name[i];
        if (!c)
        {
            while (used && name[used - 1] == L' ') --used;
            if (!used) return false;
            name[used] = 0;
            wcsncpy_s(out, sizeof(out) / sizeof(out[0]), name, _TRUNCATE);
            // A pair may straddle the end of the row.
            wchar_t& last = out[wcslen(out) - 1];
            if (last >= 0xD800 && last <= 0xDBFF) last = 0;
            return out[0] != 0;
        }
        if (c < 32 || (c >= 127 && c <= 159) || c == 0x2028 || c == 0x2029) continue;
        if (c >= 0xD800 && c <= 0xDFFF)
        {
            if (c >= 0xDC00 || i + 1 == sizeof(name) / sizeof(name[0]) ||
                name[i + 1] < 0xDC00 || name[i + 1] > 0xDFFF) return false;
            name[used++] = c;
            name[used++] = name[++i];
        }
        else if (used || c != L' ') name[used++] = c;
    }
    return false;
}

template<size_t N> void Name(const void* building, const char* definition, const char* id, wchar_t (&out)[N], const char* product = NULL)
{
    if (CustomName(building, out)) return;
    // The factory list alone lacks definitions. Before the first day closes, ask the same
    // descriptor reader as the ticket collector; keep the product as a last resort.
    char live[LANE_DEFINITION_CAPACITY];
    if (!definition)
    {
        int x, z;
        __try { definition = PanelReadPlace(building, live, &x, &z) ? live : product; }
        __except (EXCEPTION_EXECUTE_HANDLER) { definition = product; }
    }
    wchar_t friendly[116];
    StatsBuildingLabel(definition, friendly, sizeof(friendly) / sizeof(friendly[0]));
    // Give the language table the full Workshop key first. If it only yielded a prettified
    // path, use the final component as before, not a workshop directory and a numeric ID.
    if (definition && strpbrk(definition, "/\\"))
    {
        wchar_t path[116];
        StatsFriendlyName(definition, path, 116);
        if (!wcscmp(path, friendly))
        {
            const char* tail = definition;
            for (const char* at = definition; *at; ++at)
                if ((*at == '/' || *at == '\\') && at[1]) tail = at + 1;
            StatsFriendlyName(tail, friendly, 116);
        }
    }
    for (size_t length = wcslen(friendly); length && friendly[length - 1] == L' ';) friendly[--length] = 0;
    _snwprintf_s(out, N, _TRUNCATE, L"%ls (%hs)", friendly, id);
}

bool Recent(int year, int day)
{
    if (g_context.year < 0) return true;
    const long long today = (long long)g_context.year * 365 + g_context.day, ordinal = (long long)year * 365 + day;
    return ordinal <= today && ordinal >= today - DB_RECENT_DAYS;
}

Row* AddRow(const Building* of)
{
    if (g_tab != DASHBOARD_TAB_ALERTS && kFilters[g_tab][g_filter[g_tab]].type)
    {
        const StatsTextId type = of->type == STATS_TEXT_DASH_TYPE_SEWAGE ? STATS_TEXT_DASH_TYPE_WATER : of->type;
        if (type != kFilters[g_tab][g_filter[g_tab]].type) return NULL;
    }
    if (g_build->count >= DB_ROWS) { ++g_build->dropped; return NULL; }
    Row* row = &g_build->rows[g_build->count++];
    memset(row, 0, sizeof(*row));
    row->building = of->building;
    if (of->id) strncpy_s(row->id, sizeof(row->id), of->id, _TRUNCATE);
    row->type = of->type;
    row->trend = of->trend;
    // Several alerts can share one building and town lookup.
    if (of->labels)
    {
        memcpy(row->name, of->labels->name, sizeof(row->name));
        memcpy(row->town, of->labels->town, sizeof(row->town));
    }
    else
    {
        Name(of->building, of->definition, of->id, row->name, of->product);
        if (g_town && g_town(of->building, row->town, 128)) row->town[127] = 0;
        else row->town[0] = 0;
        of->labels = row;
    }
    if (of->type == STATS_TEXT_DASH_TYPE_OFFICE) row->vehicleFamily = PANEL_FAMILY_DISTRIBUTION;
    if (of->type == STATS_TEXT_DASH_TYPE_RAIL_OFFICE) row->vehicleFamily = PANEL_FAMILY_RAIL_OFFICE;
    if (of->type == STATS_TEXT_DASH_TYPE_TECHNICAL) row->vehicleFamily = PANEL_FAMILY_TECHNICAL;
    _snwprintf_s(g_line, 512, _TRUNCATE, L"%ls - %ls", row->name, StatsText(of->type));
    Line(row, g_line);
    if (of->days > 0)
    {
        wchar_t month[40], date[64];
        static const int kEnds[12] = { 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365 };
        int index = 0;
        while (index < 11 && of->day >= kEnds[index]) ++index;
        wcsncpy_s(month, 40, StatsText((StatsTextId)(STATS_TEXT_MONTH_1 + index)), _TRUNCATE);
        _snwprintf_s(date, 64, _TRUNCATE, L"%d. %ls %d", of->day - (index ? kEnds[index - 1] : 0) + 1, month, of->year);
        Line(row, STATS_TEXT_DASH_LINE_DAYS, date, Number(of->days, 0));
    }
    return row;
}

// One thing that is wrong. `weight` is from 0 to 1 and orders those of one level.
void Alert(const Building* of, bool critical, double weight, const wchar_t* problem, StatsTextId advice,
           StatsTextId reason, const wchar_t* a = L"", const wchar_t* b = L"", const wchar_t* c = L"",
           const wchar_t* d = L"", const wchar_t* e = L"")
{
    if (g_build->tab != DASHBOARD_TAB_ALERTS) return;
    const bool muted = of->id && of->id[0] && IsMuted(of->id);
    const int filter = g_filter[g_tab];
    if (filter == 3)
    {
        if (!muted) return;
    }
    else
    {
        if (filter && filter != (critical ? 1 : 2)) return;
        if (muted) { ++g_build->muted; return; }
    }
    Row* row = AddRow(of);
    if (!row) return;
    if (critical) ++g_build->critical;
    if (!(weight > 0.0)) weight = 0.0;
    if (weight > 1.0) weight = 1.0;
    row->weight = (float)((critical ? 2.0 : 1.0) + weight * 0.99);
    const Tone tone = critical ? TONE_CRITICAL : TONE_WARNING;
    Cell(row, 0, StatsText(critical ? STATS_TEXT_DASH_CRITICAL : STATS_TEXT_DASH_WARNING), row->weight, tone);
    // The cell is short of what a long name of a good needs; the whole of it is in the tooltip.
    Cell(row, 1, problem, row->weight);
    // The problem and its value are already in the row. The reason below
    // gives the criterion, not a second copy of the same observation.
    StatsFormat(g_line, 512, reason, row->cells[0], a, b, c, d, e);
    Line(row, g_line);
    Line(row, StatsText(advice));
}
#define ALERT_TEXT(...) (StatsFormat(problem, 160, __VA_ARGS__), problem)

// --- Lanes ---
LaneRecentBuilding g_lane;

// The newest day of the window on which `metric` was measured, or NULL.
const LaneValue* Latest(int metric)
{
    for (int i = g_lane.dayCount - 1; i >= 0; --i)
        if (Recent(g_lane.days[i].year, g_lane.days[i].day) && g_lane.days[i].values[metric].quantity >= 0.0f)
            return &g_lane.days[i].values[metric];
    return NULL;
}
struct Mean { int days; double quantity, capacity; };
Mean MeanOf(int metric)
{
    Mean mean = {};
    for (int i = 0; i < g_lane.dayCount; ++i)
    {
        const LaneValue* value = &g_lane.days[i].values[metric];
        if (!Recent(g_lane.days[i].year, g_lane.days[i].day) || value->quantity < 0.0f) continue;
        mean.quantity += value->quantity;
        mean.capacity += value->capacity;
        ++mean.days;
    }
    if (mean.days) { mean.quantity /= mean.days; mean.capacity /= mean.days; }
    return mean;
}
// Of its capacity, or -1 when there was none or it was not measured.
double Share(const LaneValue* value) { return value && value->capacity > 0.0f ? value->quantity / value->capacity : -1.0; }
double Share(const Mean& mean) { return mean.days && mean.capacity > 0.0 ? mean.quantity / mean.capacity : -1.0; }

Building LaneOf(StatsTextId type)
{
    Building of = { g_lane.building, type, g_lane.definition, g_lane.displayId, NULL, -1, -1, 0 };
    for (int i = 0; i < g_lane.dayCount; ++i)
        if (Recent(g_lane.days[i].year, g_lane.days[i].day))
        {
            of.year = g_lane.days[i].year;
            of.day = g_lane.days[i].day;
            ++of.days;
        }
    return of;
}

// Logistics, of trains with the wagons in the yard for what stands there: 0 type, 1 out, 2 average fill, 3 parked with cargo, 4 destinations without, 5 full / part / empty.
void VehicleRow(const Building* of, const LaneValue* out, const LaneValue* full, const LaneValue* part,
                const LaneValue* parked, const LaneValue* anyGone, const LaneValue* gone)
{
    if (g_build->tab != DASHBOARD_TAB_LOGISTICS) return;
    Row* row = AddRow(of);
    if (!row) return;
    Cell(row, 0, StatsText(of->type), of->type);
    const bool trains = of->type == STATS_TEXT_DASH_TYPE_RAIL_OFFICE;
    wchar_t text[DB_CELL];
    const double outShare = Share(out), fullShare = Share(full), partShare = Share(part);
    if (outShare >= 0.0)
    {
        _snwprintf_s(text, DB_CELL, _TRUNCATE, L"%ls%%", Percent(outShare).text);
        Cell(row, 1, text, outShare);
        Line(row, trains ? STATS_TEXT_DASH_LINE_TRAINS : STATS_TEXT_DASH_LINE_OUT, Number(out->quantity, 1), Number(out->capacity, 0));
    }
    else NoCell(row, 1);
    const LaneValue* load = of->type == STATS_TEXT_DASH_TYPE_CONSTRUCTION ? Latest(CONSTRUCTION_LOAD) :
        of->type == STATS_TEXT_DASH_TYPE_TECHNICAL ? NULL : Latest(OFFICE_LOAD);
    const double average = Share(load);
    if (average >= 0)
    {
        _snwprintf_s(text, DB_CELL, _TRUNCATE, L"%ls%%", Percent(average).text);
        Cell(row, 2, text, average);
    }
    else NoCell(row, 2);
    double light = 0.0;
    if (fullShare >= 0.0 && partShare >= 0.0)
    {
        // Rounded so that the three make a hundred.
        const int fullPercent = (int)(fullShare * 100.0 + 0.5);
        int partPercent = (int)(partShare * 100.0 + 0.5);
        if (fullPercent + partPercent > 100) partPercent = 100 - fullPercent;
        const Number a(fullPercent, 0), b(partPercent, 0), c(100 - fullPercent - partPercent, 0);
        _snwprintf_s(text, DB_CELL, _TRUNCATE, L"%ls/%ls/%ls%%", a.text, b.text, c.text);
        // More part loads than full ones: the small trips that keep an office busy with little.
        const bool trickle = partShare > fullShare && partShare >= 0.25;
        Cell(row, 5, text, fullShare, trickle ? TONE_WARNING : TONE_PLAIN);
        light = trickle ? partShare : 0.0;
    }
    else NoCell(row, 5);
    const double parkedShare = Share(parked);
    const DashboardThresholds& t = g_config.alerts;
    const bool stuck = parked && parked->quantity >= t.parkedWarn;
    if (parkedShare >= 0.0)
    {
        _snwprintf_s(text, DB_CELL, _TRUNCATE, L"%ls / %ls", Number(parked->quantity, 1).text, Number(parked->capacity, 0).text);
        const bool severe = parked->quantity >= t.parkedCrit || AtLeastPct(parkedShare, t.parkedCritPct);
        Cell(row, 3, text, parked->quantity, !stuck ? TONE_PLAIN : severe ? TONE_CRITICAL : TONE_WARNING);
        Line(row, trains ? STATS_TEXT_DASH_LINE_WAGONS : STATS_TEXT_DASH_LINE_PARKED, Number(parked->quantity, 1),
             Number(parked->capacity, 0));
    }
    else NoCell(row, 3);
    const double without = anyGone ? anyGone->quantity : -1.0;
    const bool stockout = AtLeastPct(without, t.doStockoutPct.warn);
    if (without >= 0.0)
    {
        _snwprintf_s(text, DB_CELL, _TRUNCATE, L"%ls%%", Percent(without).text);
        Cell(row, 4, text, without, AtLeastPct(without, t.doStockoutPct.crit) ? TONE_CRITICAL : stockout ? TONE_WARNING : TONE_PLAIN);
        if (gone) Line(row, STATS_TEXT_DASH_LINE_GONE, Number(gone->quantity, 1), Number(gone->capacity, 0), Percent(without));
    }
    else NoCell(row, 4);
    row->weight = (float)((stuck ? 4.0 + parkedShare : 0.0) + (stockout ? 1.0 + without : 0.0) + light * 0.5);
}

void ParkedAlert(const Building* of, const LaneValue* parked, StatsTextId message, StatsTextId advice)
{
    const DashboardThresholds& t = g_config.alerts;
    if (!parked || parked->quantity < t.parkedWarn) return;
    const double share = Share(parked);
    const bool byCount = parked->quantity >= t.parkedCrit;
    const bool byShare = !byCount && AtLeastPct(share, t.parkedCritPct);
    wchar_t problem[160];
    StatsFormat(problem, 160, message, Number(parked->quantity, parked->quantity < 0.1f ? 2 : 1), Number(parked->capacity, 0));
    if (byShare)
        Alert(of, true, 0.5 + 0.5 * share, problem, advice, STATS_TEXT_DASH_WHY_FLEET, Percent(share), Number(t.parkedCritPct, 0));
    else
        Alert(of, byCount, 0.5 + 0.5 * share, problem, advice, STATS_TEXT_DASH_WHY_PARKED,
              Number(byCount ? t.parkedCrit : t.parkedWarn, 2));
}

// Both kinds. What stands in a train office with cargo are the wagons of its yard.
void AddOffice()
{
    const bool trains = g_lane.type == PF_RAIL_DISTRIBUTION;
    const Building of = LaneOf(trains ? STATS_TEXT_DASH_TYPE_RAIL_OFFICE : STATS_TEXT_DASH_TYPE_OFFICE);
    const LaneValue *parked = Latest(OFFICE_PARKED_LADEN), *anyGone = Latest(OFFICE_ANY_GONE);
    ParkedAlert(&of, parked, trains ? STATS_TEXT_DASH_ALERT_WAGONS : STATS_TEXT_DASH_ALERT_PARKED,
                trains ? STATS_TEXT_DASH_ADVICE_WAGONS : STATS_TEXT_DASH_ADVICE_PARKED);
    const DashboardLevels& stockout = g_config.alerts.doStockoutPct;
    if (anyGone && AtLeastPct(anyGone->quantity, stockout.warn))
    {
        wchar_t problem[160];
        const bool critical = AtLeastPct(anyGone->quantity, stockout.crit);
        Alert(&of, critical, anyGone->quantity, ALERT_TEXT(STATS_TEXT_DASH_ALERT_GONE, Percent(anyGone->quantity)),
              STATS_TEXT_DASH_ADVICE_GONE, STATS_TEXT_DASH_WHY_TIME, Number(stockout.at(critical), 0));
    }
    VehicleRow(&of, Latest(OFFICE_OUT), Latest(OFFICE_FULL), Latest(OFFICE_PART), parked, anyGone, Latest(OFFICE_GONE));
}

void AddTechnical()
{
    const Building of = LaneOf(STATS_TEXT_DASH_TYPE_TECHNICAL);
    const LaneValue* parked = Latest(TECH_PARKED_LADEN);
    ParkedAlert(&of, parked, STATS_TEXT_DASH_ALERT_WASTE, STATS_TEXT_DASH_ADVICE_WASTE);
    VehicleRow(&of, Latest(TECH_OUT), NULL, NULL, parked, NULL, NULL);
}

void AddConstruction()
{
    const Building of = LaneOf(STATS_TEXT_DASH_TYPE_CONSTRUCTION);
    const int before = g_build->count;
    VehicleRow(&of, Latest(CONSTRUCTION_OUT), Latest(CONSTRUCTION_FULL), Latest(CONSTRUCTION_PART), NULL, NULL, NULL);
    if (g_build->tab != DASHBOARD_TAB_LOGISTICS || g_build->count == before) return;
    Row* row = &g_build->rows[g_build->count - 1];
    const LaneValue *buses = Latest(CONSTRUCTION_BUS_FILL), *mechanisms = Latest(CONSTRUCTION_MECHANISMS_OUT);
    if (Share(buses) >= 0.0) Line(row, STATS_TEXT_DASH_LINE_BUSES, Percent(Share(buses)));
    if (Share(mechanisms) >= 0.0)
        Line(row, STATS_TEXT_DASH_LINE_MECHANISMS, Number(mechanisms->quantity, 1), Number(mechanisms->capacity, 0));
}

// Production: 0 type, 1 output, 2 rate, 3 what holds it back or how long its fuel lasts.
enum Basis { BASIS_NONE, BASIS_WORKDAY, BASIS_DAY }; // what an output is counted over
Row* PlantRow(const Building* of, const wchar_t* output, double made, double rate, Basis basis)
{
    if (g_build->tab != DASHBOARD_TAB_PRODUCTION || Totals()) return NULL;
    Row* row = AddRow(of);
    if (!row) return NULL;
    Cell(row, 0, StatsText(of->type), of->type);
    if (output && output[0]) Cell(row, 1, output, made); else NoCell(row, 1);
    if (output && output[0] && basis != BASIS_NONE)
        Line(row, basis == BASIS_DAY ? STATS_TEXT_DASH_LINE_OUTPUT_DAY : STATS_TEXT_DASH_LINE_OUTPUT, output);
    if (rate >= 0.0)
    {
        wchar_t text[DB_CELL];
        _snwprintf_s(text, DB_CELL, _TRUNCATE, L"%ls%%", Percent(rate).text);
        Cell(row, 2, text, rate);
        row->weight = (float)(rate < 1.0 ? (1.0 - rate) * 0.5 : 0.0);
    }
    else NoCell(row, 2);
    NoCell(row, 3);
    return row;
}

// `stock` and `burned` below 0 were not measured.
void Fuel(const Building* of, Row* row, double stock, double burned)
{
    if (stock < 0.0 || burned < 0.0) return;
    wchar_t problem[160];
    const double shared = burned > 0.0 ? PanelSharedRunway(of->building, g_context.loadState) : -1.0;
    const double days = shared >= 0.0 ? shared : burned > 0.0 ? stock / burned : -1.0;
    const bool none = shared >= 0.0 ? shared == 0.0 : stock < 0.00001;
    const DashboardLevels& runway = g_config.alerts.fuelRunwayDays;
    const bool critical = days < runway.crit;
    if (none)
        Alert(of, burned > 0.0, 1.0, StatsText(STATS_TEXT_DASH_ALERT_NO_FUEL), STATS_TEXT_DASH_ADVICE_NO_FUEL,
              burned > 0.0 ? STATS_TEXT_DASH_WHY_DRY : STATS_TEXT_DASH_WHY_IDLE);
    else if (days >= 0.0 && days < runway.warn)
        Alert(of, critical, 1.0 - days / runway.warn,
              ALERT_TEXT(shared >= 0.0 ? STATS_TEXT_RUNWAY_SHARED : STATS_TEXT_DASH_ALERT_RUNWAY,
                         Below(days, runway.at(critical), shared >= 0.0 ? 2 : 1)), STATS_TEXT_DASH_ADVICE_RUNWAY,
              STATS_TEXT_DASH_WHY_RUNWAY, Number(runway.at(critical), 1));
    if (!row) return;
    Line(row, STATS_TEXT_DASH_LINE_FUEL, Number(stock), Number(burned));
    if (none)
    {
        Cell(row, 3, StatsText(STATS_TEXT_DASH_NO_FUEL), 0.0, burned > 0.0 ? TONE_CRITICAL : TONE_WARNING);
        row->weight = burned > 0.0 ? 5.0f : 3.0f;
    }
    else if (days >= 0.0)
    {
        StatsFormat(problem, 160, STATS_TEXT_DASH_FUEL_DAYS, Number(days, shared >= 0.0 ? 2 : days < 10.0 ? 1 : 0));
        Cell(row, 3, problem, days, critical ? TONE_CRITICAL : days < runway.warn ? TONE_WARNING : TONE_PLAIN);
        if (days < runway.warn) row->weight = (float)(3.0 + (1.0 - days / runway.warn) * 2.0);
    }
}

// Closed calendar days only. A missing sample is not a day of zero output. In particular,
// rates are integrated with the game's measured workday length, not a guessed constant.
struct Volumes
{
    Trend trend;
    double sum[3];
    int days[3];
    void Add(int year, int day, double amount, double workdays = 1.0)
    {
        const long long age = ((long long)g_context.year - year) * 365 + g_context.day - day;
        if (g_context.year < 0 || age <= 0 || age > 30 || amount < 0 || !(workdays > 0) || !_finite(amount * workdays)) return;
        if (age <= DB_RECENT_DAYS) trend.Add(year, day, amount * workdays);
        for (int i = age == 1 ? 0 : age <= 7 ? 1 : 2; i < 3; ++i)
        {
            sum[i] += amount * workdays;
            ++days[i];
        }
    }
};
struct Producer { wchar_t name[128]; double made; };
struct Product
{
    char key[64];
    int unit, producers;
    Volumes volumes;
    Producer top[3];
};
Product g_products[DB_ROWS]; // scratch of a Totals build; never retained by the visible table
int g_productCount;

template<size_t N> void ProductName(const char* key, wchar_t (&name)[N])
{
    const StatsTextId label = !_stricmp(key, "eletric") ? STATS_TEXT_DASH_ELECTRICITY :
        !_stricmp(key, "heat") ? STATS_TEXT_DASH_FILTER_HEAT : !_stricmp(key, "water") ? STATS_TEXT_DASH_TYPE_WATER :
        !_stricmp(key, "usagewater") ? STATS_TEXT_DASH_TYPE_SEWAGE : !_stricmp(key, "plants") ? STATS_TEXT_DASH_CROPS : STATS_TEXT_COUNT;
    if (label != STATS_TEXT_COUNT) wcsncpy_s(name, N, StatsText(label), _TRUNCATE);
    else StatsResourceLabel(key, name, N);
}
void Amount(double quantity, int unit, wchar_t (&out)[DB_CELL])
{
    if (unit == STATS_UNIT_COUNT || unit == STATS_UNIT_UNKNOWN) wcscpy_s(out, DB_CELL, Number(quantity).text);
    else StatsFormat(out, DB_CELL, unit == STATS_UNIT_VOLUME ? STATS_TEXT_DASH_CUBIC : unit == STATS_UNIT_ELECTRIC ? STATS_TEXT_DASH_MWH
        : unit == STATS_UNIT_HEAT ? STATS_TEXT_DASH_GJ : STATS_TEXT_DASH_TONNES, Number(quantity));
}
void Periods(const Volumes& volume, int unit, wchar_t (&amounts)[3][DB_CELL])
{
    for (int i = 0; i < 3; ++i)
        if (volume.days[i]) Amount(volume.sum[i], unit, amounts[i]);
        else wcscpy_s(amounts[i], DB_CELL, L"-");
}
void Production(const Building& of, Row* row, const char* key, int unit, const Volumes& volume)
{
    if (row)
    {
        wchar_t name[56], amounts[3][DB_CELL], periods[180];
        ProductName(key, name);
        Periods(volume, unit, amounts);
        StatsFormat(periods, 180, STATS_TEXT_DASH_PERIODS, amounts[0], amounts[1], amounts[2]);
        _snwprintf_s(g_line, 512, _TRUNCATE, L"%ls - %ls", name, periods);
        Line(row, g_line);
        if (!row->summary[0])
        {
            wcsncpy_s(row->summary, 160, g_line, _TRUNCATE);
            row->trend = volume.trend;
            row->trend.unit = unit;
            row->trend.label = STATS_TEXT_DASH_COL_OUTPUT;
        }
    }
    if (!Totals() || !volume.days[2]) return;
    // Key on the game's name and unit, never translated text. Include secondary outputs.
    int index = 0;
    while (index < g_productCount && (g_products[index].unit != unit || _stricmp(g_products[index].key, key))) ++index;
    if (index == DB_ROWS) { ++g_build->dropped; return; }
    Product& product = g_products[index];
    if (index == g_productCount)
    {
        memset(&product, 0, sizeof(product));
        strncpy_s(product.key, sizeof(product.key), key, _TRUNCATE);
        product.unit = unit;
        ++g_productCount;
    }
    ++product.producers;
    for (int i = 0; i < 3; ++i)
    {
        product.volumes.sum[i] += volume.sum[i];
        product.volumes.days[i] += volume.days[i];
    }
    for (int i = 0; i < 3; ++i)
    {
        if (product.top[i].name[0] && product.top[i].made >= volume.sum[2]) continue;
        for (int j = 2; j > i; --j) product.top[j] = product.top[j - 1];
        Name(of.building, of.definition, of.id, product.top[i].name, of.product);
        product.top[i].made = volume.sum[2];
        break;
    }
}
void ProductRows()
{
    for (int index = 0; index < g_productCount; ++index)
    {
        const Product& product = g_products[index];
        Row* row = &g_build->rows[g_build->count++];
        memset(row, 0, sizeof(*row));
        ProductName(product.key, row->name);
        row->weight = (float)product.volumes.sum[2];
        Cell(row, 0, Number(product.producers, 0), product.producers);
        wchar_t amounts[3][DB_CELL];
        Periods(product.volumes, product.unit, amounts);
        for (int i = 0; i < 3; ++i)
            if (product.volumes.days[i]) Cell(row, i + 1, amounts[i], product.volumes.sum[i]);
            else NoCell(row, i + 1);
        Line(row, row->name);
        Line(row, STATS_TEXT_DASH_TOP);
        for (const Producer& producer : product.top)
        {
            if (!producer.name[0]) break;
            wchar_t amount[DB_CELL];
            Amount(producer.made, product.unit, amount);
            _snwprintf_s(g_line, 512, _TRUNCATE, L"%ls: %ls", producer.name, amount);
            Line(row, g_line);
        }
        if (!_stricmp(product.key, "plants")) Line(row, STATS_TEXT_DASH_CROP_NOTE);
    }
}

void AddPower()
{
    const Building of = LaneOf(STATS_TEXT_DASH_TYPE_POWER);
    const Mean made = MeanOf(POWER_ELECTRICITY), burned = MeanOf(POWER_FUEL), factor = MeanOf(POWER_FACTOR),
               staff = MeanOf(POWER_STAFF);
    const LaneValue* stock = Latest(POWER_FUEL_STOCK);
    wchar_t output[DB_CELL] = {};
    if (made.days) StatsFormat(output, DB_CELL, STATS_TEXT_DASH_MWH, Number(made.quantity));
    Row* row = PlantRow(&of, output, made.quantity, factor.days ? factor.quantity : -1.0, BASIS_WORKDAY);
    Volumes volume = {};
    for (int i = 0; i < g_lane.dayCount; ++i)
    {
        const LaneDay& day = g_lane.days[i];
        volume.Add(day.year, day.day, day.values[POWER_ELECTRICITY].quantity, day.workdays);
    }
    Production(of, row, "eletric", STATS_UNIT_ELECTRIC, volume);
    if (staff.days) Line(row, STATS_TEXT_DASH_LINE_STAFF, Number(staff.quantity, 1), Number(staff.capacity, 0));
    Fuel(&of, row, stock ? stock->quantity : -1.0, burned.days ? burned.quantity : -1.0);
}

void AddFarm()
{
    const Building of = LaneOf(STATS_TEXT_DASH_TYPE_FARM);
    const LaneValue *store = Latest(FARM_STORE), *fields = Latest(FARM_IN_FIELDS), *growth = Latest(FARM_GROWTH);
    wchar_t output[DB_CELL] = {}, text[DB_CELL];
    if (store) StatsFormat(output, DB_CELL, STATS_TEXT_DASH_TONNES, Number(store->quantity));
    Row* row = PlantRow(&of, output, store ? store->quantity : -1.0, -1.0, BASIS_NONE);
    // There is no harvest counter. Net rises in the combined daily stocks are a proxy:
    // moving grain from field to store is not another harvest. Never bridge a gap.
    Volumes volume = {};
    for (int i = 1; i < g_lane.dayCount; ++i)
    {
        const LaneDay& a = g_lane.days[i - 1];
        const LaneDay& b = g_lane.days[i];
        if (((long long)b.year - a.year) * 365 + b.day - a.day != 1 ||
            a.values[FARM_STORE].quantity < 0 || a.values[FARM_IN_FIELDS].quantity < 0 ||
            b.values[FARM_STORE].quantity < 0 || b.values[FARM_IN_FIELDS].quantity < 0) continue;
        const double gain = (b.values[FARM_STORE].quantity + b.values[FARM_IN_FIELDS].quantity) -
                            (a.values[FARM_STORE].quantity + a.values[FARM_IN_FIELDS].quantity);
        volume.Add(b.year, b.day, gain > 0.0 ? gain : 0.0);
    }
    Production(of, row, "plants", STATS_UNIT_MASS, volume);
    if (!row) return;
    Line(row, STATS_TEXT_DASH_CROP_NOTE);
    if (store) Line(row, STATS_TEXT_DASH_LINE_FARM, Number(store->quantity), Number(store->capacity, 0),
                    fields ? Number(fields->quantity).text : L"-");
    if (growth) Line(row, STATS_TEXT_DASH_LINE_GROWTH, Percent(growth->quantity));
    const double full = Share(store);
    if (full < 0.0) return;
    StatsFormat(text, DB_CELL, STATS_TEXT_DASH_IN_STORE, Percent(full));
    Cell(row, 3, text, full, full >= 0.95 ? TONE_WARNING : TONE_PLAIN);
    row->weight = full >= 0.95 ? 1.5f : 0.0f;
}

// Civic: 0 type, 1 what comes, 2 what goes, 3 how full it is or what is sold out.
Row* CivicRow(const Building* of, const wchar_t* in, double inKey, const wchar_t* away, double awayKey)
{
    if (g_build->tab != DASHBOARD_TAB_CIVIC) return NULL;
    Row* row = AddRow(of);
    if (!row) return NULL;
    Cell(row, 0, StatsText(of->type), of->type);
    if (in && in[0]) Cell(row, 1, in, inKey); else NoCell(row, 1);
    if (away && away[0]) Cell(row, 2, away, awayKey); else NoCell(row, 2);
    NoCell(row, 3);
    return row;
}

void AddStand()
{
    const LaneValue *full = Latest(STAND_FULL), *some = Latest(STAND_SOME_FULL);
    const float all = full ? full->quantity : -1.0f, any = some ? some->quantity : all;
    const DashboardLevels& trash = g_config.alerts.trashFullPct;
    const float worst = any > all ? any : all;
    const bool overflows = AtLeastPct(worst, trash.warn);
    const bool critical = AtLeastPct(worst, trash.crit);
    if (g_tab == DASHBOARD_TAB_ALERTS && !overflows) return;
    Building of = LaneOf(STATS_TEXT_DASH_TYPE_STAND);
    g_build->trash.label = of.trend.label = STATS_TEXT_DASH_TREND_WASTE;
    // Days that have both, so that the two sums are of the same time. A day with a gap has neither.
    double made = 0.0, taken = 0.0;
    int days = 0;
    for (int i = 0; i < g_lane.dayCount; ++i)
    {
        const LaneValue* values = g_lane.days[i].values;
        if (!Recent(g_lane.days[i].year, g_lane.days[i].day) || values[STAND_GENERATED].quantity < 0.0f ||
            values[STAND_COLLECTED].quantity < 0.0f) continue;
        for (Trend* series : { &of.trend, &g_build->trash })
            series->Add(g_lane.days[i].year, g_lane.days[i].day, values[STAND_GENERATED].quantity, values[STAND_COLLECTED].quantity);
        made += values[STAND_GENERATED].quantity;
        taken += values[STAND_COLLECTED].quantity;
        ++days;
    }
    ++g_build->stands;
    if (days)
    {
        made /= days;
        taken /= days;
        g_build->generated += made;
        g_build->collected += taken;
        ++g_build->measured;
    }
    if (overflows) ++g_build->overflowing;
    wchar_t problem[160], in[DB_CELL] = {}, away[DB_CELL] = {}, state[DB_CELL];
    if (g_tab == DASHBOARD_TAB_ALERTS)
    {
        const bool every = AtLeastPct(all, trash.at(critical));
        Alert(&of, critical, worst,
              ALERT_TEXT(every ? STATS_TEXT_DASH_ALERT_FULL : STATS_TEXT_DASH_ALERT_SOME_FULL, Percent(every ? all : any)),
              STATS_TEXT_DASH_ADVICE_FULL, STATS_TEXT_DASH_WHY_TIME, Number(trash.at(critical), 0));
        return;
    }
    if (days)
    {
        StatsFormat(in, DB_CELL, STATS_TEXT_DASH_TONNES, Number(made));
        StatsFormat(away, DB_CELL, STATS_TEXT_DASH_TONNES, Number(taken));
    }
    Row* row = CivicRow(&of, in, made, away, taken);
    if (!row) return;
    if (days) Line(row, STATS_TEXT_DASH_LINE_TRASH, Number(made), Number(taken));
    const LaneValue* stored = Latest(STAND_STORED);
    const double fill = Share(stored);
    if (fill >= 0.0)
    {
        Line(row, STATS_TEXT_DASH_LINE_STORED, Number(stored->quantity), Number(stored->capacity));
        StatsFormat(state, DB_CELL, STATS_TEXT_DASH_STAND_STATE, Percent(fill), any >= 0.0f ? Percent(any).text : L"-");
        Cell(row, 3, state, fill, critical ? TONE_CRITICAL : overflows ? TONE_WARNING : TONE_PLAIN);
    }
    if (all >= 0.0f) Line(row, STATS_TEXT_DASH_LINE_FULL, Percent(all), Percent(any));
    row->weight = (float)((critical ? 4.0 + worst : overflows ? 2.0 + worst : 0.0) + (fill > 0.0 ? fill * 0.5 : 0.0));
}

void AddService()
{
    static const StatsTextId kGoods[SERVICE_GOODS] = { STATS_TEXT_GOOD_FOOD, STATS_TEXT_GOOD_MEAT,
        STATS_TEXT_GOOD_CLOTHES, STATS_TEXT_GOOD_ELECTRONICS, STATS_TEXT_GOOD_ALCOHOL };
    const Building of = LaneOf(g_lane.type == PF_SHOP ? STATS_TEXT_DASH_TYPE_SHOP : STATS_TEXT_DASH_TYPE_SERVICE);
    const Mean served = MeanOf(SERVICE_SERVED), waiting = MeanOf(SERVICE_WAITING);
    wchar_t problem[160], list[160] = {}, state[DB_CELL] = {};
    const DashboardThresholds& t = g_config.alerts;
    const DashboardLevels& shelf = t.shopEmptyPct;
    int worst = -1;
    double gone = 0.0;
    for (int good = 0; good < SERVICE_GOODS; ++good)
    {
        const Mean empty = MeanOf(SERVICE_EMPTY + good);
        if (!empty.days || !(empty.quantity > 0.0)) continue;
        if (g_tab == DASHBOARD_TAB_CIVIC)
        {
            const size_t used = wcslen(list);
            _snwprintf_s(list + used, 160 - used, _TRUNCATE, L"%ls%ls %ls%%", used ? L", " : L"", StatsText(kGoods[good]),
                         Percent(empty.quantity).text);
            if (empty.quantity > gone) { gone = empty.quantity; worst = good; }
            continue;
        }
        if (AtLeastPct(empty.quantity, shelf.warn))
        {
            const bool critical = AtLeastPct(empty.quantity, shelf.crit);
            Alert(&of, critical, empty.quantity,
                  ALERT_TEXT(STATS_TEXT_DASH_ALERT_SOLD_OUT, StatsText(kGoods[good]), Percent(empty.quantity)),
                  STATS_TEXT_DASH_ADVICE_SOLD_OUT, STATS_TEXT_DASH_WHY_TIME, Number(shelf.at(critical), 0));
        }
    }
    const bool crowded = waiting.days && waiting.quantity >= t.queuePeople.warn &&
                         waiting.quantity >= served.capacity * t.queueCapacityPct.warn / 100.0;
    const bool crushed = crowded && waiting.quantity >= t.queuePeople.crit &&
                         waiting.quantity >= served.capacity * t.queueCapacityPct.crit / 100.0;
    if (g_tab == DASHBOARD_TAB_ALERTS && crowded)
        Alert(&of, crushed, waiting.quantity / (waiting.quantity + served.capacity + 1.0),
              ALERT_TEXT(STATS_TEXT_DASH_ALERT_CROWDED, Number(waiting.quantity, 1), Number(served.capacity, 0)),
              STATS_TEXT_DASH_ADVICE_CROWDED, STATS_TEXT_DASH_WHY_QUEUE, Number(t.queuePeople.at(crushed), 0),
              Number(t.queueCapacityPct.at(crushed), 0));
    if (g_tab == DASHBOARD_TAB_ALERTS) return;
    Row* row = CivicRow(&of, served.days ? Number(served.quantity, 1).text : L"", served.quantity,
                        waiting.days ? Number(waiting.quantity, 1).text : L"", waiting.quantity);
    if (!row) return;
    if (crowded) row->tones[2] = (unsigned char)(crushed ? TONE_CRITICAL : TONE_WARNING);
    if (served.days) Line(row, STATS_TEXT_DASH_LINE_SERVED, Number(served.quantity, 1), Number(served.capacity, 0),
                          waiting.days ? Number(waiting.quantity, 1).text : L"-");
    if (worst >= 0)
    {
        _snwprintf_s(state, DB_CELL, _TRUNCATE, L"%ls %ls%%", StatsText(kGoods[worst]), Percent(gone).text);
        Cell(row, 3, state, gone, AtLeastPct(gone, shelf.crit) ? TONE_CRITICAL : AtLeastPct(gone, shelf.warn) ? TONE_WARNING : TONE_PLAIN);
        Line(row, STATS_TEXT_DASH_LINE_SOLD_OUT, list);
    }
    row->weight = (float)((AtLeastPct(gone, shelf.warn) ? 2.0 : 0.0) + gone + (crushed ? 2.0 : crowded ? 1.0 : 0.0));
}

// False when a snapshot was being written the whole time. The list on the screen stays then.
bool AddLane(int family, void (*add)())
{
    BuildingLane* lane = PanelFamilyLane(family);
    const int slots = LaneSlots(lane);
    const int days = g_tab == DASHBOARD_TAB_PRODUCTION ? LANE_RECENT_DAYS : DB_RECENT_DAYS + 1;
    for (int slot = 0; slot < slots; ++slot)
    {
        const int found = LaneCopyRecent(lane, slot, &g_lane, days);
        if (found < 0) return false;
        if (found && g_lane.loadState == g_context.loadState && Eligible(g_lane.building)) add();
    }
    return true;
}

// --- The others ---
void Resource(const char* name, double amount, int unit, wchar_t (&out)[DB_CELL])
{
    wchar_t friendly[28], quantity[24];
    StatsFriendlyName(name, friendly, 28);
    StatsFormat(quantity, 24, unit == STATS_UNIT_VOLUME ? STATS_TEXT_DASH_CUBIC : unit == STATS_UNIT_ELECTRIC ? STATS_TEXT_DASH_MWH
                              : unit == STATS_UNIT_HEAT ? STATS_TEXT_DASH_GJ : STATS_TEXT_DASH_TONNES, Number(amount));
    _snwprintf_s(out, DB_CELL, _TRUNCATE, L"%ls %ls", friendly, quantity);
}

bool AddFactories()
{
    static StatsRenderFactoryRef factory;
    static FactoryDays days;
    for (int index = 0; index < DB_FACTORIES; ++index)
    {
        const int found = StatsRenderCopyFactoryAt(index, &factory);
        if (found < 0) return false;
        if (!found) break;
        if (factory.loadState != g_context.loadState || factory.outputCount < 1 || factory.outputCount > STATS_RENDER_METRIC_CAPACITY ||
            factory.inputCount < 0 || factory.inputCount > STATS_RENDER_METRIC_CAPACITY) continue;
        if (!Eligible(factory.building)) continue;
        const int known = CopyFactoryDays(&factory, &days);
        if (known < 0) return false;
        char id[8];
        _snprintf_s(id, sizeof(id), _TRUNCATE, "F%04d", factory.logicalId);
        Building of = { factory.building, STATS_TEXT_DASH_TYPE_FACTORY, known && days.definition[0] ? days.definition : NULL,
                        id, factory.outputs[0].name, -1, -1, 0 };
        int limits[FACTORY_LIMIT_COUNT] = {}, shortDays[STATS_RENDER_METRIC_CAPACITY] = {};
        double made = 0.0, factor = 0.0, workers = 0.0, needed = 0.0;
        int madeDays = 0;
        Volumes volumes[STATS_RENDER_METRIC_CAPACITY] = {};
        for (int i = 0; known && i < days.count; ++i)
        {
            const StatsRenderDailyFrame* day = &days.days[(days.first + i) % DB_FACTORY_DAYS];
            if (g_tab == DASHBOARD_TAB_PRODUCTION)
                for (int m = 0; m < day->outputCount && m < STATS_RENDER_METRIC_CAPACITY; ++m)
                {
                    const int slot = day->outputs[m].descriptorSlot;
                    if (slot >= factory.outputCount) continue;
                    // Prefer recorded transactions; otherwise use the panel's integrated recipe estimate.
                    double amount = day->outputs[m].quantity;
                    for (int j = 0; j < day->acceptedOutputCount && j < STATS_RENDER_METRIC_CAPACITY; ++j)
                        if (day->acceptedOutputs[j].descriptorSlot == slot) { amount = day->acceptedOutputs[j].quantity; break; }
                    volumes[slot].Add(day->year, day->day, amount);
                }
            if (!Recent(day->year, day->day)) continue;
            // When the calendar cannot be read, Recent accepts everything. Keep
            // the factory rate and its alerts on the latest week even then.
            if (i < days.count - DB_RECENT_DAYS) continue;
            of.year = day->year;
            of.day = day->day;
            ++of.days;
            unsigned inputs = 0;
            const int limit = StatsFactoryDayLimit(&factory, day, &inputs, g_config.alerts.workerMissingWarnPct);
            if (limit >= 0 && limit < FACTORY_LIMIT_COUNT) ++limits[limit];
            for (int slot = 0; slot < factory.inputCount; ++slot)
                if (inputs & (1u << slot)) ++shortDays[slot];
            of.trend.label = STATS_TEXT_DASH_TREND_RATE;
            of.trend.Add(day->year, day->day, 100.0 * day->factor);
            factor += day->factor;
            workers += day->workers;
            needed += day->workersNeeded;
            for (int metric = 0; metric < day->outputCount && metric < STATS_RENDER_METRIC_CAPACITY; ++metric)
                if (day->outputs[metric].descriptorSlot == 0) { made += day->outputs[metric].quantity; ++madeDays; break; }
        }
        wchar_t output[DB_CELL] = {}, problem[160];
        if (madeDays && g_tab == DASHBOARD_TAB_PRODUCTION && !Totals())
            Resource(factory.outputs[0].name, made / madeDays, factory.primaryOutputUnit, output);
        Row* row = PlantRow(&of, output, madeDays ? made / madeDays : -1.0, of.days ? factor / of.days : -1.0, BASIS_DAY);
        for (int slot = 0; slot < factory.outputCount; ++slot)
            Production(of, row, factory.outputs[slot].name, factory.outputs[slot].unitKind, volumes[slot]);
        if (!of.days) { Line(row, StatsText(STATS_TEXT_COLLECTING)); continue; }
        const Number total(of.days, 0);
        const DashboardThresholds& t = g_config.alerts;
        const DashboardLevels& shortage = t.factoryShortPct;
        const double productivity = factor / of.days;
        auto chronicLimit = [&](int limit, int count, double share) {
            if (count < t.factoryShortMinDays || !AtLeastPct(share, shortage.warn)) return false;
            if (limit == FACTORY_LIMIT_INPUT_SHORT || limit == FACTORY_LIMIT_WORKERS || limit == FACTORY_LIMIT_WASTE_FULL)
                return productivity >= 0.0 && !AtLeastPct(productivity, t.factoryMinProductivityPct);
            return true;
        };
        static const struct { int limit; StatsTextId alert, advice, cell; } kLimits[] = {
            { FACTORY_LIMIT_WASTE_FULL, STATS_TEXT_DASH_ALERT_WASTE_FULL, STATS_TEXT_DASH_ADVICE_WASTE_FULL, STATS_TEXT_DASH_LIMIT_WASTE },
            { FACTORY_LIMIT_INPUT_SHORT, STATS_TEXT_DASH_ALERT_INPUTS, STATS_TEXT_DASH_ADVICE_INPUT, STATS_TEXT_DASH_LIMIT_INPUTS },
            { FACTORY_LIMIT_WORKERS, STATS_TEXT_DASH_ALERT_WORKERS, STATS_TEXT_DASH_ADVICE_WORKERS, STATS_TEXT_DASH_LIMIT_WORKERS },
            { FACTORY_LIMIT_POWER, STATS_TEXT_DASH_ALERT_POWER, STATS_TEXT_DASH_ADVICE_POWER, STATS_TEXT_DASH_LIMIT_POWER },
            { FACTORY_LIMIT_OUTPUT_FULL, STATS_TEXT_COUNT, STATS_TEXT_COUNT, STATS_TEXT_DASH_LIMIT_OUTPUT },
            { FACTORY_LIMIT_IDLE, STATS_TEXT_COUNT, STATS_TEXT_COUNT, STATS_TEXT_DASH_LIMIT_IDLE },
        };
        int main = -1;
        for (int i = 0; i < (int)(sizeof(kLimits) / sizeof(kLimits[0])); ++i)
        {
            const int count = limits[kLimits[i].limit];
            const double share = (double)count / of.days;
            if (count && (main < 0 || count > limits[kLimits[main].limit])) main = i;
            if (kLimits[i].alert == STATS_TEXT_COUNT || !chronicLimit(kLimits[i].limit, count, share)) continue;
            // One good that was short on all of those days is named.
            int only = -1;
            for (int slot = 0; kLimits[i].limit == FACTORY_LIMIT_INPUT_SHORT && slot < factory.inputCount; ++slot)
                if (shortDays[slot] == count) only = only < 0 ? slot : -2;
            wchar_t good[28] = {};
            if (only >= 0) StatsFriendlyName(factory.inputs[only].name, good, 28);
            const Number seen(count, 0);
            if (good[0]) StatsFormat(problem, 160, STATS_TEXT_DASH_ALERT_INPUT, good, seen, total);
            else StatsFormat(problem, 160, kLimits[i].alert, seen, total);
            const bool critical = AtLeastPct(share, shortage.crit);
            const Number threshold(shortage.at(critical), 0), minimum(t.factoryShortMinDays, 0);
            if (kLimits[i].limit == FACTORY_LIMIT_POWER)
                Alert(&of, critical, share, problem, kLimits[i].advice, STATS_TEXT_DASH_WHY_POWER, Percent(share), threshold, minimum);
            else
                Alert(&of, critical, share, problem, kLimits[i].advice, STATS_TEXT_DASH_WHY_SHORT,
                      Below(productivity * 100.0, t.factoryMinProductivityPct), Number(t.factoryMinProductivityPct, 0),
                      Percent(share), threshold, minimum);
        }
        if (!row) continue;
        Line(row, STATS_TEXT_DASH_LINE_STAFF, Number(workers / of.days, 1), Number(needed / of.days, 0));
        StatsFormat(g_line, 512, STATS_TEXT_LIMIT_COUNTS, Number(limits[FACTORY_LIMIT_OUTPUT_FULL], 0),
                    Number(limits[FACTORY_LIMIT_INPUT_SHORT], 0), Number(limits[FACTORY_LIMIT_POWER], 0),
                    Number(limits[FACTORY_LIMIT_WORKERS], 0), Number(limits[FACTORY_LIMIT_IDLE], 0),
                    Number(limits[FACTORY_LIMIT_NONE], 0));
        Line(row, g_line);
        if (limits[FACTORY_LIMIT_WASTE_FULL])
            Line(row, STATS_TEXT_LIMIT_WASTE_COUNT, Number(limits[FACTORY_LIMIT_WASTE_FULL], 0));
        if (main < 0) continue;
        const int count = limits[kLimits[main].limit];
        const double share = (double)count / of.days;
        StatsFormat(problem, 160, kLimits[main].cell, Number(count, 0), total);
        const bool chronic = chronicLimit(kLimits[main].limit, count, share);
        const bool severe = chronic && kLimits[main].alert != STATS_TEXT_COUNT && AtLeastPct(share, shortage.crit);
        Cell(row, 3, problem, share, severe ? TONE_CRITICAL : chronic ? TONE_WARNING : TONE_PLAIN);
        row->weight = (float)(share * (severe ? 4.0 : chronic ? 2.5 : 1.0));
    }
    return true;
}

// The mean of the days of the last week that `value` finds valid, or -1.
template <typename Day, typename Value>
double RecentMean(const Day* days, int count, Value value)
{
    double sum = 0.0;
    int found = 0;
    for (int i = count - 1; i >= 0; --i)
    {
        double quantity = 0.0;
        if (!Recent(days[i].year, days[i].day) || !value(&days[i], &quantity)) continue;
        sum += quantity;
        ++found;
    }
    return found ? sum / found : -1.0;
}
template <typename Day>
void CountDays(const Day* days, int count, Building* of)
{
    for (int i = 0; i < count; ++i)
        if (Recent(days[i].year, days[i].day)) { of->year = days[i].year; of->day = days[i].day; ++of->days; }
}

bool AddHeating()
{
    static HeatRenderBuilding plant;
    for (int index = 0; index < HEAT_HISTORY_MAX_BUILDINGS; ++index)
    {
        const int found = HeatHistoryCopyBuildingAt(index, &plant, g_tab == DASHBOARD_TAB_ALERTS ? DB_RECENT_DAYS + 1 : DB_FACTORY_DAYS);
        if (found < 0) return false;
        if (!found) break;
        if (plant.loadState != g_context.loadState || plant.dayCount < 0 || plant.dayCount > HEAT_HISTORY_RENDER_DAYS) continue;
        if (!Eligible(plant.building)) continue;
        Building of = { plant.building, STATS_TEXT_DASH_TYPE_HEAT, plant.definition, plant.displayId, NULL, -1, -1, 0 };
        CountDays(plant.days, plant.dayCount, &of);
        const double made = RecentMean(plant.days, plant.dayCount, [](const HeatRenderDay* day, double* out) {
            *out = day->generatedGJ; return day->generatedValid != 0; });
        const double burned = RecentMean(plant.days, plant.dayCount, [](const HeatRenderDay* day, double* out) {
            *out = day->fuelConsumed; return day->fuelConsumedValid != 0; });
        const double factor = RecentMean(plant.days, plant.dayCount, [](const HeatRenderDay* day, double* out) {
            *out = day->factor; return day->factorValid != 0; });
        double stock = -1.0;
        const HeatRenderDay* staff = NULL;
        for (int i = plant.dayCount - 1; i >= 0; --i)
        {
            if (!Recent(plant.days[i].year, plant.days[i].day)) continue;
            if (stock < 0.0 && plant.days[i].fuelStockValid) stock = plant.days[i].fuelStock;
            if (!staff && plant.days[i].staffingValid) staff = &plant.days[i];
        }
        wchar_t output[DB_CELL] = {};
        if (made >= 0.0) StatsFormat(output, DB_CELL, STATS_TEXT_DASH_GJ, Number(made));
        Row* row = PlantRow(&of, output, made, factor, BASIS_WORKDAY);
        Volumes volume = {};
        for (int i = 0; i < plant.dayCount; ++i)
        {
            const HeatRenderDay& day = plant.days[i];
            if (!day.partial && day.generatedValid) volume.Add(day.year, day.day, day.generatedGJ, day.workdays);
        }
        Production(of, row, "heat", STATS_UNIT_HEAT, volume);
        // A heating plant runs as the weather asks: a low rate alone is nothing to look at.
        if (row) row->weight = 0.0f;
        if (staff) Line(row, STATS_TEXT_DASH_LINE_STAFF, Number(staff->workers, 1), Number(staff->workersMax, 0));
        Fuel(&of, row, stock, burned);
    }
    return true;
}

bool AddWater()
{
    static WaterRenderBuilding plant;
    for (int index = 0; index < WATER_HISTORY_MAX_BUILDINGS; ++index)
    {
        const int found = WaterHistoryCopyBuildingAt(index, &plant, DB_FACTORY_DAYS);
        if (found < 0) return false;
        if (!found) break;
        if (plant.loadState != g_context.loadState || plant.dayCount < 0 || plant.dayCount > WATER_HISTORY_RENDER_DAYS) continue;
        if (!Eligible(plant.building)) continue;
        Building of = { plant.building, plant.treatmentKind == WATER_TREATMENT_TYPE_98 ? STATS_TEXT_DASH_TYPE_SEWAGE
                                                                                       : STATS_TEXT_DASH_TYPE_WATER,
                        plant.definition, plant.displayId, NULL, -1, -1, 0 };
        CountDays(plant.days, plant.dayCount, &of);
        const double made = RecentMean(plant.days, plant.dayCount, [](const WaterRenderDay* day, double* out) {
            *out = day->rateM3PerDay; return day->rateValid != 0; });
        const double factor = RecentMean(plant.days, plant.dayCount, [](const WaterRenderDay* day, double* out) {
            *out = day->productivity; return day->productivityValid != 0; });
        const double workers = RecentMean(plant.days, plant.dayCount, [](const WaterRenderDay* day, double* out) {
            *out = day->workers; return day->staffingValid != 0; });
        const double needed = RecentMean(plant.days, plant.dayCount, [](const WaterRenderDay* day, double* out) {
            *out = day->workersNeeded; return day->staffingValid != 0; });
        wchar_t output[DB_CELL] = {};
        if (made >= 0.0) StatsFormat(output, DB_CELL, STATS_TEXT_DASH_CUBIC, Number(made));
        Row* row = PlantRow(&of, output, made, factor, BASIS_WORKDAY);
        Volumes volume = {};
        for (int i = 0; i < plant.dayCount; ++i)
        {
            const WaterRenderDay& day = plant.days[i];
            if (!day.partial && day.rateValid) volume.Add(day.year, day.day, day.rateM3PerDay, day.workdays);
        }
        Production(of, row, plant.treatmentKind == WATER_TREATMENT_TYPE_98 ? "usagewater" : "water", STATS_UNIT_VOLUME, volume);
        if (workers >= 0.0) Line(row, STATS_TEXT_DASH_LINE_STAFF, Number(workers, 1), Number(needed, 0));
    }
    return true;
}

bool AddMines()
{
    static MineRenderBuilding mine;
    for (int index = 0; index < MINE_HISTORY_MAX_BUILDINGS; ++index)
    {
        const int found = MineHistoryCopyBuildingAt(index, &mine, DB_FACTORY_DAYS);
        if (found < 0) return false;
        if (!found) break;
        if (mine.loadState != g_context.loadState || mine.dayCount < 0 || mine.dayCount > MINE_HISTORY_RENDER_DAYS) continue;
        if (!Eligible(mine.building)) continue;
        Building of = { mine.building, STATS_TEXT_DASH_TYPE_MINE, mine.definition, mine.displayId, NULL, -1, -1, 0 };
        CountDays(mine.days, mine.dayCount, &of);
        const double made = RecentMean(mine.days, mine.dayCount, [](const MineRenderDay* day, double* out) {
            *out = day->extracted; return day->extractedValid != 0 && !day->partial; });
        wchar_t output[DB_CELL] = {};
        if (made >= 0.0) Resource(mine.resource, made, mine.unitKind, output);
        Row* row = PlantRow(&of, output, made, -1.0, BASIS_DAY);
        Volumes volume = {};
        for (int i = 0; i < mine.dayCount; ++i)
        {
            const MineRenderDay& day = mine.days[i];
            if (!day.partial && day.extractedValid) volume.Add(day.year, day.day, day.extracted);
        }
        Production(of, row, mine.resource, mine.unitKind, volume);
    }
    return true;
}

bool AddStations()
{
    static StationRecentBuilding station;
    for (int index = 0; index < STORAGE_MAX_BUILDINGS; ++index)
    {
        const int found = StationHistoryCopyRecent(index, &station);
        if (found < 0) return false;
        if (!found) break;
        if (found != 1 || station.loadState != g_context.loadState) continue;
        if (!Eligible(station.building)) continue;
        Building of = { station.building, STATS_TEXT_DASH_TYPE_STATION, station.definition, station.displayId, NULL, -1, -1, 0 };
        CountDays(station.days, station.dayCount, &of);
        const double served = RecentMean(station.days, station.dayCount, [](const StationRecentDay* day, double* out) {
            *out = day->served; return day->served >= 0.0f; });
        const double left = RecentMean(station.days, station.dayCount, [](const StationRecentDay* day, double* out) {
            *out = day->gaveUp; return day->gaveUp >= 0.0f; });
        wchar_t problem[160], state[DB_CELL];
        const double share = served >= 0.0 && left >= 0.0 && served + left > 0.0 ? left / (served + left) : -1.0;
        const DashboardLevels& pct = g_config.alerts.stationGaveUpPct;
        const DashboardLevels& people = g_config.alerts.stationGaveUpPeople;
        const bool bad = AtLeastPct(share, pct.warn) && left >= people.warn;
        const bool worse = bad && AtLeastPct(share, pct.crit) && left >= people.crit;
        if (bad) Alert(&of, worse, share, ALERT_TEXT(STATS_TEXT_DASH_ALERT_GAVE_UP, Percent(share), Number(left, 0)),
                       STATS_TEXT_DASH_ADVICE_GAVE_UP, STATS_TEXT_DASH_WHY_STATION,
                       Number(pct.at(worse), 0), Number(people.at(worse), 0));
        if (!Civic(STATS_TEXT_DASH_TYPE_STATION)) continue;
        Row* row = AddRow(&of);
        if (!row) continue;
        const double waiting = RecentMean(station.days, station.dayCount, [](const StationRecentDay* day, double* out) {
            *out = day->waiting; return day->waiting >= 0.0f; });
        const double fill = RecentMean(station.days, station.dayCount, [](const StationRecentDay* day, double* out) {
            *out = day->busFillPct / 100.0; return day->busFillPct >= 0.0f; });
        if (waiting >= 0.0) Cell(row, 0, Number(waiting, 0), waiting); else NoCell(row, 0);
        if (served >= 0.0) Cell(row, 1, Number(served, 0), served); else NoCell(row, 1);
        if (served >= 0.0 && left >= 0.0) Line(row, STATS_TEXT_DASH_LINE_STATION, Number(served, 0), Number(left, 0));
        if (share >= 0.0)
        {
            _snwprintf_s(state, DB_CELL, _TRUNCATE, L"%ls%%", Percent(share).text);
            Cell(row, 2, state, share, worse ? TONE_CRITICAL : bad ? TONE_WARNING : TONE_PLAIN);
            row->weight = (float)((worse ? 3.0 : bad ? 1.5 : 0.0) + share);
        }
        else NoCell(row, 2);
        if (fill >= 0.0)
        {
            _snwprintf_s(state, DB_CELL, _TRUNCATE, L"%ls%%", Percent(fill).text);
            Cell(row, 3, state, fill);
        }
        else NoCell(row, 3);
    }
    return true;
}

// The factory provider observes a tank's ability to meet recipe demand, not
// pipe flow. Only a separate volume meter can select the m3/day display.
bool AddConsumers()
{
    static FactoryWaterRow snapshots[DB_FACTORIES];
    const int count = g_consumers(snapshots, DB_FACTORIES);
    if (count < 0) return false; // snapshot busy
    for (int i = 0; i < count && i < DB_FACTORIES; ++i)
    {
        const FactoryWaterRow& source = snapshots[i];
        if (source.loadState != g_context.loadState || !Eligible(source.building) || !Recent(source.year, source.day)) continue;
        char id[16];
        _snprintf_s(id, sizeof(id), _TRUNCATE, "F%04d", source.logicalId);
        Building of = { source.building, STATS_TEXT_DASH_CONSUMER, NULL, id, NULL, source.year, source.day, 0 };
        if (g_waterHistory)
        {
            DashboardWaterDay days[DB_RECENT_DAYS + 1] = {};
            const int n = g_waterHistory(&source, days, DB_RECENT_DAYS + 1);
            if (n < 0) return false;
            of.trend.label = STATS_TEXT_DASH_TREND_FLOW;
            for (int j = 0; j < n && j <= DB_RECENT_DAYS; ++j)
                if (Recent(days[j].year, days[j].day) && days[j].demand >= 0)
                    of.trend.Add(days[j].year, days[j].day, days[j].flow, days[j].demand);
        }
        else
        {
            of.trend.label = STATS_TEXT_DASH_TREND_LOW;
#ifdef STATS_DAILY_WATER_HISTORY
            static FactoryDays days;
            static StatsRenderFactoryRef ref;
            ref.logicalId = source.logicalId; ref.loadState = source.loadState; ref.generation = source.generation;
            const int found = CopyFactoryDays(&ref, &days);
            if (found < 0) return false;
            for (int j = 0; found && j < days.count; ++j)
            {
                const auto& d = days.days[(days.first + j) % DB_FACTORY_DAYS];
                if (d.waterDays && Recent(d.year, d.day) && (source.year != d.year || source.day != d.day))
                    of.trend.Add(d.year, d.day, d.waterLowFlowPercent, d.qualityDays ? d.waterQualityPercent : -1);
            }
#endif
            of.trend.Add(source.year, source.day, source.lowFlowPercent, source.qualityPercent);
        }
        Row* row = CivicRow(&of, L"", -1, L"", -1);
        if (!row) continue;
        if (g_waterHistory && of.trend.count)
        {
            const Point& last = of.trend.points[of.trend.count - 1];
            Cell(row, 1, Number(last.a), last.a);
            Cell(row, 2, Number(last.b), last.b);
        }
        else if (!g_waterHistory)
        {
            if (source.lowFlowPercent >= 0) Cell(row, 1, Number(source.lowFlowPercent), source.lowFlowPercent);
            if (source.qualityPercent >= 0) Cell(row, 2, Number(source.qualityPercent), source.qualityPercent);
        }
        row->weight = source.lowFlowPercent;
    }
    return true;
}

// --- Putting a list together ------------------------------------------------------------------------
int g_orderColumn;
bool g_orderUp;
int CompareRows(const void* a, const void* b)
{
    const Row* left = &g_build->rows[*(const unsigned short*)a];
    const Row* right = &g_build->rows[*(const unsigned short*)b];
    float x = left->weight, y = right->weight;
    int names = 0;
    if (g_orderColumn == DB_COLUMNS)
    {
        const int town = wcscmp(left->town, right->town);
        if (town) return g_orderUp ? -town : town;
    }
    if (g_orderColumn > 0 && g_orderColumn < DB_COLUMNS) { x = left->keys[g_orderColumn - 1]; y = right->keys[g_orderColumn - 1]; }
    if (g_orderColumn != 0 && x != y) return (x > y ? -1 : 1) * (g_orderUp ? -1 : 1);
    if (g_orderColumn > 0 && left->weight != right->weight) return left->weight > right->weight ? -1 : 1;
    names = wcscmp(left->name, right->name);
    if (names) return g_orderColumn == 0 && g_orderUp ? -names : names;
    return (int)*(const unsigned short*)a - (int)*(const unsigned short*)b; // the same twice in a row
}

void Sort(Table* table)
{
    Table* was = g_build;
    g_build = table;
    for (int i = 0; i < table->count; ++i) table->order[i] = (unsigned short)i;
    g_orderColumn = g_sortColumn[table->tab];
    g_orderUp = g_sortUp[table->tab];
    qsort(table->order, (size_t)table->count, sizeof(table->order[0]), CompareRows);
    g_build = was;
}

// Into the table that is not on the screen.
enum Built { BUILT, BUILD_BUSY /* something was being written: try again */, BUILD_CHANGED /* another load, or none */ };
Built Build()
{
    Table* table = &g_tables[g_shown ^ 1];
    Row* rows = table->rows;
    unsigned short* order = table->order;
    memset(table, 0, sizeof(*table));
    table->rows = rows;
    table->order = order;
    table->tab = g_tab;
    table->filter = g_filter[g_tab];
    g_build = table;
    if (g_tab != DASHBOARD_TAB_SETTINGS) IndexBuildings();
    g_productCount = 0;
    // Select before touching any lane: unrelated writers must not stall a
    // filtered view. Alerts need only families with a rule, not all producers.
    const bool alerts = g_tab == DASHBOARD_TAB_ALERTS;
    const Filter& filter = kFilters[g_tab][g_filter[g_tab]];
    const auto wants = [&](StatsTextId type) {
        return alerts || filter.label == STATS_TEXT_DASH_FILTER_ALL || Totals() || filter.type == type;
    };
    if (alerts || g_tab == DASHBOARD_TAB_LOGISTICS)
        if ((wants(STATS_TEXT_DASH_TYPE_OFFICE) && !AddLane(PANEL_FAMILY_DISTRIBUTION, AddOffice)) ||
            (wants(STATS_TEXT_DASH_TYPE_RAIL_OFFICE) && !AddLane(PANEL_FAMILY_RAIL_OFFICE, AddOffice)) ||
            (wants(STATS_TEXT_DASH_TYPE_TECHNICAL) && !AddLane(PANEL_FAMILY_TECHNICAL, AddTechnical)) ||
            (!alerts && wants(STATS_TEXT_DASH_TYPE_CONSTRUCTION) && !AddLane(PANEL_FAMILY_CONSTRUCTION, AddConstruction))) return BUILD_BUSY;
    if (alerts || g_tab == DASHBOARD_TAB_PRODUCTION)
        if ((wants(STATS_TEXT_DASH_TYPE_FACTORY) && !AddFactories()) ||
            (wants(STATS_TEXT_DASH_TYPE_HEAT) && !AddHeating()) ||
            (wants(STATS_TEXT_DASH_TYPE_POWER) && !AddLane(PANEL_FAMILY_POWER, AddPower)) ||
            (!alerts && wants(STATS_TEXT_DASH_TYPE_WATER) && !AddWater()) ||
            (!alerts && wants(STATS_TEXT_DASH_TYPE_MINE) && !AddMines()) ||
            (!alerts && wants(STATS_TEXT_DASH_TYPE_FARM) && !AddLane(PANEL_FAMILY_FARMS, AddFarm))) return BUILD_BUSY;
    if (alerts || g_tab == DASHBOARD_TAB_CIVIC)
        if ((wants(STATS_TEXT_DASH_TYPE_STAND) && !AddLane(PANEL_FAMILY_TRASH_STANDS, AddStand)) ||
            ((wants(STATS_TEXT_DASH_TYPE_SHOP) || wants(STATS_TEXT_DASH_TYPE_SERVICE)) && !AddLane(PANEL_FAMILY_SERVICES, AddService)) ||
            (wants(STATS_TEXT_DASH_TYPE_STATION) && !AddStations()) ||
            (!alerts && wants(STATS_TEXT_DASH_CONSUMER) && g_consumers && !AddConsumers())) return BUILD_BUSY;
    if (Totals()) ProductRows();
    // A load may have come between the first of them and the last.
    DashboardContext now;
    if (!g_config.context(&now) || now.loadState != g_context.loadState) return BUILD_CHANGED;
    table->loadState = g_context.loadState;
    Sort(table);
    return BUILT;
}

// The republic they were of is gone, and its buildings with it: every address, and what was clicked on.
void Forget()
{
    for (Table& table : g_tables) { table.count = 0; table.critical = 0; table.muted = 0; table.loadState = 0; }
    g_mutedCount = 0;
    g_detail = g_focus = NULL;
    g_focusPending = g_clicked = g_escape = false;
    g_wheel = 0.0f;
    g_dragging = false;
    g_hitCount = 0;
    g_dirty = true;
}

// Before anything is done with what is left of the last frame. What is on the screen is never of another
// republic, or of none.
void Settle()
{
    DashboardContext now = {};
    g_settled = g_config.context(&now) && now.loadState != 0;
    if (!g_settled) now.loadState = 0;
    if (!g_settled) now.folder[0] = 0;
    else now.folder[sizeof(now.folder) - 1] = 0;
    const bool loadChanged = now.loadState != g_context.loadState;
    const bool folderChanged = strcmp(now.folder, g_context.folder) != 0;
    if (now.loadState != g_context.loadState) Forget();
    if (now.year != g_context.year || now.day != g_context.day || folderChanged) g_dirty = true;
    g_context = now;
    if (g_settled && (loadChanged || folderChanged)) LoadMuted();
}

void Refresh()
{
    if (!g_settled) return;
    const ULONGLONG clock = g_clock();
    const bool due = g_retryAt ? clock >= g_retryAt : clock - g_builtAt >= DB_REFRESH_MS;
    if (g_dirty || due)
    {
        const Built built = Build();
        // Try a busy snapshot again next frame. If it stays busy, don't redo
        // the whole list every frame. Input and calendar changes bypass both timers.
        const bool retrying = g_retryAt && !g_dirty;
        g_retryAt = built == BUILD_BUSY ? clock + (retrying ? DB_BUSY_RETRY_MS : 0) : 0;
        g_dirty = false;
        if (built == BUILT)
        {
            g_shown ^= 1;
            g_builtAt = clock;
        }
        else if (built == BUILD_CHANGED)
        {
            Forget();
            g_context.loadState = 0;
            g_context.folder[0] = 0;
            g_settled = false;
        }
    }
    Table* shown = &g_tables[g_shown];
    if (shown->loadState != g_context.loadState || shown->tab != g_tab || shown->filter != g_filter[g_tab])
        { shown->count = 0; shown->critical = 0; shown->muted = 0; shown->loadState = 0; }
}

// Resolve the anchor of the displayed ticket only on a click. The snapshot may be
// reordered by now, and the office need no longer have this destination assigned.
__declspec(noinline) void* ReadDestination(const Destination& destination)
{
    unsigned char* game = g_exeBase + DB_GAME;
    void** begin = *(void***)(game + g_config.buildingsBeginOffset);
    const size_t bytes = *(ULONG_PTR*)(game + g_config.buildingsEndOffset) - (ULONG_PTR)begin;
    if (!begin || !bytes || bytes % sizeof(void*) || bytes / sizeof(void*) > _countof(g_nextSlot) ||
        !StatsSampleRange(begin, bytes)) return NULL;
    for (size_t i = 0; i < bytes / sizeof(void*); ++i)
    {
        void* building = begin[i];
        if (!StatsSampleRange(building, 1)) continue;
        char live[LANE_DEFINITION_CAPACITY];
        int x, z;
        if (PanelReadPlace(building, live, &x, &z) && x == destination.x && z == destination.z &&
            !strcmp(live, destination.definition)) return building;
    }
    return NULL;
}

__declspec(noinline) void* FindDestination(const Destination& destination)
{
    __try { return ReadDestination(destination); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}

// --- To a building ----------------------------------------------------------------------------------
// As the game's own "move camera to time-lapse camera position" does it, from the same place in the
// frame: the position, a point one unit ahead of it, and CalculateView. The camera keeps its angle and
// about its distance. `loadState` is that of the republic the building was seen in.
// Only on an explicit click. Recheck membership immediately before reading
// the target. If it disappeared, cancel the jump before any camera writes.
static __declspec(noinline) bool ReadJump(void* building, unsigned char* camera,
                                          float* target, float* from, float* front)
{
    unsigned char* game = g_exeBase + DB_GAME;
    void** begin = *(void***)(game + g_config.buildingsBeginOffset);
    size_t bytes = *(ULONG_PTR*)(game + g_config.buildingsEndOffset) - (ULONG_PTR)begin;
    if (!bytes || bytes % sizeof(void*) || bytes / sizeof(void*) > 1024 * 1024 ||
        !StatsSampleRange(begin, bytes)) return false;
    size_t i = 0;
    while (i < bytes / sizeof(void*) && begin[i] != building) ++i;
    unsigned char* position = (unsigned char*)building + g_config.positionXOffset;
    if (i == bytes / sizeof(void*) || !StatsSampleRange(position, 3 * sizeof(float)) ||
        !StatsSampleRange(camera, DB_C_FRONT + 3 * sizeof(float)) ||
        !StatsSampleRange(building, PF_B_DEMOLISHED + 1) ||
        *((unsigned char*)building + PF_B_DEMOLISHED)) return false;
    memcpy(target, position, 3 * sizeof(float));
    memcpy(from, camera + DB_C_POSITION, 3 * sizeof(float));
    memcpy(front, camera + DB_C_FRONT, 3 * sizeof(float));
    return true;
}

__declspec(noinline) void JumpTo(void* building, long long loadState)
{
    DashboardContext now = {};
    if (!g_config.context(&now) || !now.loadState || now.loadState != loadState) return;
    if (!g_config.clickToJump || !g_cameraKnown || !building) return;
    unsigned char* camera = g_exeBase + DB_CAMERA;
    float target[3], from[3], front[3];
    __try { if (!ReadJump(building, camera, target, from, front)) return; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    for (int i = 0; i < 3; ++i)
        if (!_finite(target[i]) || !_finite(from[i]) || !_finite(front[i]) || fabsf(target[i]) > 50000.0f) return;
    const float length = sqrtf(front[0] * front[0] + front[1] * front[1] + front[2] * front[2]);
    if (!(length > 0.01f)) return;
    for (int i = 0; i < 3; ++i) front[i] /= length;
    if (front[1] > -0.25f)
    {
        // Along the ground, or at the sky. From there a building would be behind the next hill.
        const float flat = sqrtf(front[0] * front[0] + front[2] * front[2]);
        front[0] = flat > 0.01f ? front[0] / flat * 0.8f : 0.0f;
        front[2] = flat > 0.01f ? front[2] / flat * 0.8f : 0.8f;
        front[1] = -0.6f;
    }
    float distance = (from[1] - target[1]) / -front[1];
    if (!(distance >= 80.0f)) distance = 80.0f;
    if (distance > 600.0f) distance = 600.0f;
    float ahead[3];
    for (int i = 0; i < 3; ++i)
    {
        from[i] = target[i] - front[i] * distance;
        ahead[i] = from[i] + front[i];
    }
    (*(t_SetVector*)(g_exeBase + DB_SETPOSITION_IAT))(camera, from);
    (*(t_SetVector*)(g_exeBase + DB_SETLOOKAT_IAT))(camera, ahead);
    (*(t_CalculateView*)(g_exeBase + DB_CALCULATE_IAT))(camera, NULL, NULL);
}

// --- On the screen ----------------------------------------------------------------------------------
// In units of DPI 1.
#define DB_WIDTH        960.0f
#define DB_MARGIN       4.0f   // kept to the edges of the screen
// Content inset, independent of the native title strip. Reserve the vertical
// rim proportionally: at most 960 wide, but up to 40 rows tall.
#define DB_PAD_X        22.0f
#define DB_PAD          12.0f
#define DB_TITLE_H      34.0f
#define DB_TABS_H       28.0f
#define DB_FILTER_H     27.0f
#define DB_BANNER_H     44.0f  // two lines, on the civic tab
#define DB_HEAD_H       24.0f
#define DB_ROW_H        23.0f
#define DB_FOOT_H       30.0f
#define DB_WIDE         840.0f // from here on there is room for the type of a building
#define DB_ONE_ROW      880.0f // and from here on for a route beside its figures

const float kPaper[4] = { 0.957f, 0.929f, 0.878f, 1 }, kStripe[4] = { 0.925f, 0.890f, 0.820f, 1 },
            kTitle[4] = { 0.584f, 0.200f, 0.180f, 1 }, kDark[4] = { 0.463f, 0.141f, 0.125f, 1 },
            kBand[4] = { 0.878f, 0.827f, 0.733f, 1 }, kTab[4] = { 0.839f, 0.769f, 0.663f, 1 },
            kLight[4] = { 0.973f, 0.875f, 0.659f, 1 }, kBorder[4] = { 0.541f, 0.424f, 0.322f, 1 },
            kAmber[4] = { 0.670f, 0.355f, 0.061f, 1 }, kGreen[4] = { 0.172f, 0.431f, 0.310f, 1 },
            kTrack[4] = { 0.801f, 0.793f, 0.763f, 1 };
#define DB_INK          0xFF221C18u
#define DB_INK_WARNING  0xFF8A4300u
#define DB_INK_CRITICAL 0xFF762420u
#define DB_INK_MUTED    0xFF705F59u
#define DB_INK_TITLE    0xFFFFF4DCu
const unsigned long kInk[4] = { DB_INK, DB_INK_WARNING, DB_INK_CRITICAL, DB_INK_MUTED };

struct Column { StatsTextId title; float width; bool right, wide; }; // `wide`: only where there is room
struct Layout { int count; Column columns[DB_COLUMNS]; };
// The building's column comes first and gets what the others leave.
const Layout kLayouts[DASHBOARD_TABS] = {
    { 2, { { STATS_TEXT_DASH_COL_LEVEL, 92.0f, false, false }, { STATS_TEXT_DASH_COL_PROBLEM, 276.0f, false, false } } },
    { 6, { { STATS_TEXT_DASH_COL_TYPE, 84.0f, false, true }, { STATS_TEXT_DASH_COL_OUT, 68.0f, true, false },
           { STATS_TEXT_DASH_COL_LOADS, 68.0f, true, false }, { STATS_TEXT_DASH_COL_PARKED, 119.0f, true, false },
           { STATS_TEXT_DASH_COL_STOCKOUTS, 76.0f, true, false }, { STATS_TEXT_DASH_LINE_LOADS, 134.0f, true, true } } },
    { 4, { { STATS_TEXT_DASH_COL_TYPE, 96.0f, false, true }, { STATS_TEXT_DASH_COL_OUTPUT, 190.0f, false, false },
           { STATS_TEXT_DASH_COL_FACTOR, 56.0f, true, false }, { STATS_TEXT_DASH_COL_LIMIT, 142.0f, false, false } } },
    { 4, { { STATS_TEXT_DASH_COL_TYPE, 96.0f, false, true }, { STATS_TEXT_DASH_COL_IN, 116.0f, true, false },
           { STATS_TEXT_DASH_COL_AWAY, 116.0f, true, false }, { STATS_TEXT_DASH_COL_STATE, 158.0f, false, false } } },
};

float g_cursorX, g_cursorY;
bool g_cursor;
StatsDrawSurface g_surface;
int g_pages;

bool Inside(float x, float y, float left, float top, float width, float height)
{
    return x >= left && x < left + width && y >= top && y < top + height;
}
bool OverWindow(float x, float y) { return g_drawn && Inside(x, y, g_x, g_y, g_width, g_height); }

bool AddHit(float x, float y, float width, float height, HitKind kind, int value = 0, void* building = NULL,
            const DoJobTicket* ticket = NULL)
{
    if (g_hitCount < DB_HITS)
    {
        Hit& hit = g_hits[g_hitCount++];
        hit = { x, y, width, height, kind, value, building, g_context.loadState };
        if (ticket)
        {
            hit.destination.x = ticket->destX;
            hit.destination.z = ticket->destZ;
            strcpy_s(hit.destination.definition, ticket->destName);
        }
    }
    return g_cursor && !g_dragging && Inside(g_cursorX, g_cursorY, x, y, width, height);
}

// One line within `room`. What is too long ends in three dots.
const wchar_t* Fit(bool small, const wchar_t* text, float room, wchar_t (&cut)[256], float& width)
{
    width = StatsDrawTextWidth(small, text);
    if (width > room)
    {
        int length = (int)wcslen(text);
        if (length > 250) length = 250;
        // By halves: the measure is not of single letters, they are kerned.
        int fits = 0, over = length;
        while (over - fits > 1)
        {
            const int middle = (fits + over) / 2;
            wcsncpy_s(cut, 256, text, (size_t)middle);
            wcscat_s(cut, 256, L"...");
            if (StatsDrawTextWidth(small, cut) <= room) fits = middle; else over = middle;
        }
        if (!fits) { width = 0.0f; return L""; }
        while (fits > 1 && text[fits - 1] == L' ') --fits;
        wcsncpy_s(cut, 256, text, (size_t)fits);
        wcscat_s(cut, 256, L"...");
        text = cut;
        width = StatsDrawTextWidth(small, text);
    }
    return text;
}
void Put(bool small, float x, float y, float room, unsigned long ink, const wchar_t* text, int align = 0)
{
    wchar_t cut[256];
    float width;
    text = Fit(small, text, room, cut, width);
    if (!*text) return;
    if (align == 1) x += (room - width) * 0.5f;
    if (align == 2) x += room - width;
    StatsDrawLabel(small, x, y, ink, text);
}

// A building, whose number stays in sight however little room there is.
void PutName(float x, float y, float room, const wchar_t* name)
{
    const wchar_t* number = wcsrchr(name, L'(');
    if (!number) { Put(true, x, y, room, DB_INK, name); return; }
    if (StatsDrawTextWidth(true, name) <= room) { StatsDrawLabel(true, x, y, DB_INK, name); return; }
    const float tail = StatsDrawTextWidth(true, number) + g_surface.dpi * 4.0f;
    wchar_t head[128];
    wcsncpy_s(head, 128, name, (size_t)(number - name));
    // So long that it does not fit, whatever `head` alone would do.
    if (tail < room) Put(true, x, y, room - tail, DB_INK, head);
    Put(true, x, y, room, DB_INK, number, 2);
}

void Frame(float x, float y, float width, float height, float thickness, const float* ink)
{
    StatsDrawFill(x, y, width, thickness, ink);
    StatsDrawFill(x, y + height - thickness, width, thickness, ink);
    StatsDrawFill(x, y, thickness, height, ink);
    StatsDrawFill(x + width - thickness, y, thickness, height, ink);
}

float TextY(float top, float height, bool small = true)
{
    return top + (height - StatsDrawLineHeight(small)) * 0.5f;
}

void Center(float x, float y, float width, float height, const wchar_t* text, unsigned long ink = DB_INK, bool small = true)
{
    Put(small, x, TextY(y, height, small), width, ink, text, 1);
}

void Bar(float x, float top, float width, double share, bool inverted, const wchar_t* label)
{
    const float u = g_surface.dpi;
    const float* colour = AtLeastPct(share, 85) ? (inverted ? kTitle : kGreen) :
        AtLeastPct(share, 40) ? kAmber : (inverted ? kGreen : kTitle);
    // Keep text readable across the colour boundary: a thin gauge underneath
    // the centred label, not pale letters on top of two different backgrounds.
    const float y = top + u * (DB_ROW_H - 4);
    StatsDrawFill(x, y, width, 3 * u, kTrack);
    StatsDrawFill(x, y, width * (float)(share > 1 ? 1 : share), 3 * u, colour);
    Center(x, top, width, (DB_ROW_H - 3) * u, label);
}

bool Control(float x, float y, float width, float height, const wchar_t* text, HitKind kind, bool on, int value = 0)
{
    const float u = g_surface.dpi;
    const bool over = on && AddHit(x, y, width, height, kind, value);
    StatsDrawFill(x, y, width, height, over ? kLight : kTab);
    Center(x + u * 2, y, width - u * 4, height, text, on ? DB_INK : DB_INK_MUTED);
    return over;
}

// Every piece of `text`, which may have line breaks, in lines of at most `room`.
int Wrap(const wchar_t* text, float room, wchar_t (*lines)[DB_TIP_WIDTH], int capacity, float* widest)
{
    int count = 0;
    *widest = 0.0f;
    while (*text && count < capacity)
    {
        wchar_t* line = lines[count];
        int length = 0;
        float width = 0.0f;
        while (*text && *text != L'\n')
        {
            // One more word, with the spaces before it.
            int next = 0;
            while (text[next] == L' ') ++next;
            if (text[next] && text[next] != L'\n')
                do { ++next; } while (!StatsWordBreak(text[next - 1], text[next]));
            if (length + next >= DB_TIP_WIDTH) { if (length) break; next = DB_TIP_WIDTH - 1; }
            memcpy(line + length, text, (size_t)next * sizeof(wchar_t));
            line[length + next] = 0;
            float with = StatsDrawTextWidth(true, line);
            if (with > room && length) { line[length] = 0; break; }
            // A player's title or workshop id may have no spaces at all.
            while (with > room && next > 1)
            {
                line[--next] = 0;
                with = StatsDrawTextWidth(true, line);
            }
            length += next;
            text += next;
            width = with;
        }
        line[length] = 0;
        if (*text == L'\n') ++text;
        else while (*text == L' ') ++text;
        if (width > *widest) *widest = width;
        ++count;
    }
    return count;
}

// Non-alert rows have a column guide rather than a second copy of the
// figures. The only counts in this box describe a threshold or a live list.
const wchar_t* RowHint(const Row* row)
{
    static wchar_t text[4096];
    if (Totals() || g_tab == DASHBOARD_TAB_ALERTS) wcsncpy_s(text, 4096, row->detail, _TRUNCATE);
    else
    {
        const StatsTextId guide = g_tab == DASHBOARD_TAB_PRODUCTION ? STATS_TEXT_DASH_PLANT_HELP :
            g_tab == DASHBOARD_TAB_LOGISTICS ? (row->vehicleFamily == PANEL_FAMILY_RAIL_OFFICE ? STATS_TEXT_DASH_RAIL_HELP : STATS_TEXT_DASH_FLEET_HELP) :
            row->type == STATS_TEXT_DASH_TYPE_STAND ? STATS_TEXT_DASH_TRASH_HELP :
            row->type == STATS_TEXT_DASH_CONSUMER ? STATS_TEXT_DASH_WATER_HELP :
            row->type == STATS_TEXT_DASH_TYPE_STATION ? STATS_TEXT_DASH_STATION_HELP : STATS_TEXT_DASH_SERVICE_HELP;
        _snwprintf_s(text, 4096, _TRUNCATE, L"%ls - %ls\n%ls", row->name, StatsText(row->type), StatsText(guide));
    }
    auto append = [&](const wchar_t* line) {
        wcsncat_s(text, 4096, L"\n", _TRUNCATE);
        wcsncat_s(text, 4096, line, _TRUNCATE);
    };
    if (row->town[0]) append(row->town);
    if (row->type == STATS_TEXT_DASH_TYPE_HEAT || row->type == STATS_TEXT_DASH_TYPE_POWER)
    {
        const double shared = PanelSharedRunway(row->building, g_context.loadState);
        if (shared >= 0.0)
        {
            StatsFormat(g_line, 512, STATS_TEXT_RUNWAY_SHARED, Number(shared, 2));
            append(g_line);
        }
    }
    if (g_targets && (row->vehicleFamily == PANEL_FAMILY_DISTRIBUTION || row->vehicleFamily == PANEL_FAMILY_RAIL_OFFICE))
    {
        static PanelEmptyTarget targets[PANEL_EMPTY_LIMIT];
        int stocked = -1;
        const int n = g_targets(row->vehicleFamily, row->building, targets, PANEL_EMPTY_LIMIT, &stocked);
        if (n > 0)
        {
            append(StatsText(STATS_TEXT_DASH_TARGETS));
            for (int i = 0; i < n && i < PANEL_EMPTY_LIMIT; ++i)
            {
                _snwprintf_s(g_line, 512, _TRUNCATE, L"%.127ls - %.63ls", targets[i].targetBuildingName, targets[i].resourceName);
                append(g_line);
            }
            if (stocked >= 0) append(StatsText(stocked ? STATS_TEXT_DASH_STOCK : STATS_TEXT_DASH_NO_STOCK));
        }
    }
    return text;
}

// Wrap rather than ellipsize a vehicle in the tooltip. Long custom names can
// span several lines. Keep the list live even on frames reusing the table.
int StuckLines(const Row* row, float most, wchar_t (*lines)[DB_TIP_WIDTH], float* widest)
{
    if (!row || !row->vehicleFamily) return 0;
    static PanelStuckVehicle vehicles[PANEL_STUCK_LIMIT];
    const int count = PanelFamilyCopyStuckVehicles(row->vehicleFamily, row->building, vehicles, PANEL_STUCK_LIMIT);
    if (!count) return 0;
    int used = Wrap(StatsText(STATS_TEXT_STUCK_NOW), most, lines, DB_TIP_LINES, widest);
    for (int i = 0; i < count && used < DB_TIP_LINES; ++i)
    {
        const auto& vehicle = vehicles[i];
        wchar_t good[96];
        StatsResourceLabel(vehicle.resourceName, good, 96);
        StatsFormat(g_line, 512, STATS_TEXT_STUCK_VEHICLE, vehicle.vehicleName, Number(vehicle.tons), good);
        float width;
        used += Wrap(g_line, most, lines + used, DB_TIP_LINES - used, &width);
        if (width > *widest) *widest = width;
    }
    return used;
}

void DrawTip(const wchar_t* text, const Row* row)
{
    static wchar_t lines[DB_TIP_LINES][DB_TIP_WIDTH];
    const float u = g_surface.dpi, margin = u * DB_MARGIN, pad = u * 8.0f;
    const float most = g_surface.width - margin * 2.0f - pad * 2.0f;
    static wchar_t stuck[DB_TIP_LINES][DB_TIP_WIDTH];
    float listWidth = 0.0f;
    int extra = StuckLines(row, most, stuck, &listWidth);
    const float step = u * (extra ? 18.5f : 20.0f);
    float widest = 0.0f, room = u * 420.0f < most ? u * 420.0f : most;
    int count = Wrap(text, room, lines, DB_TIP_LINES, &widest);
    // Rather wide than cut off below.
    while (((float)(count + extra) * step + pad * 2.0f > g_surface.height - margin * 2.0f || count == DB_TIP_LINES) && room < most)
    {
        room = room * 1.4f < most ? room * 1.4f : most;
        count = Wrap(text, room, lines, DB_TIP_LINES, &widest);
    }
    const int fit = (int)((g_surface.height - margin * 2.0f - pad * 2.0f) / step);
    if (extra > fit - 2) extra = (std::max)(0, fit - 2);
    if (count + extra > fit) count = fit - extra;
    if (count < 1) return;
    if (listWidth > widest) widest = listWidth < most ? listWidth : most;
    const float width = widest + pad * 2.0f, height = (float)(count + extra) * step + pad * 2.0f;
    float x = g_cursorX + u * 18.0f, y = g_cursorY + u * 20.0f;
    if (x + width > g_surface.width - margin) x = g_surface.width - margin - width;
    if (y + height > g_surface.height - margin) y = g_cursorY - u * 12.0f - height;
    if (y < margin) y = margin;
    if (x < margin) x = margin;
    StatsDrawBarrier();
    StatsDrawFill(x, y, width, height, kPaper);
    Frame(x, y, width, height, u * 1.5f, kBorder);
    for (int i = 0; i < count; ++i)
        StatsDrawLabel(true, x + pad, y + pad + (float)i * step, i ? DB_INK : DB_INK_CRITICAL, lines[i]);
    for (int i = 0; i < extra; ++i)
        Put(true, x + pad, y + pad + (float)(count + i) * step, widest, i ? DB_INK : DB_INK_CRITICAL, stuck[i]);
}

float VerticalPad(float height) { return (std::max)(DB_PAD, ceilf(height * 0.024f)); }
// window_big.png is 1024 x 850. Its red strip occupies rows 36..76.
// Start inside the rounded shoulders and cover the entire strip even at 40 rows.
float TitleTop(float height) { return height * (30.0f / 850); }
float TitleHeight(float height) { return (std::max)(DB_TITLE_H, height * (47.0f / 850)); }

// The size of the window, the same on every tab, and no more rows than the screen has room for.
int Measure()
{
    const float u = g_surface.dpi;
    const float across = g_surface.width / u - DB_MARGIN * 2.0f, down = g_surface.height / u - DB_MARGIN * 2.0f;
    const float fixed = DB_TABS_H + DB_FILTER_H + DB_BANNER_H + DB_HEAD_H + DB_FOOT_H;
    // Account for both the minimum title height and its proportional size on tall frames.
    const float body = fixed + DB_ROW_H * g_config.maxRows;
    const float limit = (std::min)(down, (std::max)((body + DB_TITLE_H) / (1 - 0.024f - 30.0f / 850),
                                                   body / (1 - 0.024f - 77.0f / 850)));
    const float around = fixed + VerticalPad(limit) + TitleTop(limit) + TitleHeight(limit);
    int rows = (int)((down - around) / DB_ROW_H);
    if (rows > g_config.maxRows) rows = g_config.maxRows;
    if (rows < 1) rows = 1;
    g_width = floorf(u * (DB_WIDTH < across ? DB_WIDTH : across));
    g_height = floorf(u * (around + DB_ROW_H * (float)rows));
    if (g_tab == DASHBOARD_TAB_SETTINGS && g_height < 380 * u) g_height = (std::min)(380 * u, down * u);
    if (!g_placed)
    {
        g_x = floorf((g_surface.width - g_width) * 0.5f);
        g_y = floorf((g_surface.height - g_height) * 0.35f);
        g_placed = true;
    }
    const float margin = u * DB_MARGIN;
    if (g_x > g_surface.width - margin - g_width) g_x = g_surface.width - margin - g_width;
    if (g_y > g_surface.height - margin - g_height) g_y = g_surface.height - margin - g_height;
    if (g_x < margin) g_x = margin;
    if (g_y < margin) g_y = margin;
    return rows;
}

void Turn(int by)
{
    const int before = g_page;
    g_page += by;
    if (g_page >= g_pages) g_page = g_pages - 1;
    if (g_page < 0) g_page = 0;
    // Turn(0) just clamps the page during layout, not a request for new data.
    if (by && g_page != before) g_dirty = true;
}

// Edit a copy. Only Save (or an explicit reset) publishes it to the next
// table rebuild. Other dashboard settings never pass through this form.
struct Option { StatsTextId label; const char *warn, *crit; DashboardLevels DashboardThresholds::*member; };
const Option kOptions[] = {
    { STATS_TEXT_DASH_SHORT, "factory_short_warn_pct", "factory_short_crit_pct", &DashboardThresholds::factoryShortPct },
    { STATS_TEXT_DASH_RUNWAY, "fuel_runway_warn_days", "fuel_runway_crit_days", &DashboardThresholds::fuelRunwayDays },
    { STATS_TEXT_DASH_OVERFLOW, "trash_full_warn_pct", "trash_full_crit_pct", &DashboardThresholds::trashFullPct },
    { STATS_TEXT_DASH_DO_EMPTY, "do_stockout_warn_pct", "do_stockout_crit_pct", &DashboardThresholds::doStockoutPct },
    { STATS_TEXT_DASH_SHOP, "shop_empty_warn_pct", "shop_empty_crit_pct", &DashboardThresholds::shopEmptyPct },
    { STATS_TEXT_DASH_GAVE_UP, "station_gave_up_warn_pct", "station_gave_up_crit_pct", &DashboardThresholds::stationGaveUpPct }
};
const char* const kLanguages[] = { "auto", "en", "ru", "pl", "de", "zh_cn" };
const wchar_t* const kLanguageLabels[] = { L"Auto", L"EN", L"RU", L"PL", L"DE", L"ZH-CN" };
DashboardConfig g_edit;
int g_language;
StatsTextId g_status;
char g_ini[MAX_PATH];

void PrepareSettings()
{
    g_edit = g_config;
    g_status = STATS_TEXT_COUNT;
    g_ini[0] = 0;
    if (g_host && g_host->pluginDir && *g_host->pluginDir &&
        _snprintf_s(g_ini, MAX_PATH, _TRUNCATE, "%s\\stats.ini", g_host->pluginDir) < 0) g_ini[0] = 0;
    if (g_host && (!g_ini[0] || GetFileAttributesA(g_ini) == INVALID_FILE_ATTRIBUTES))
    {
        char dir[MAX_PATH], path[MAX_PATH];
        if (StatsModuleDirectory(dir) && _snprintf_s(path, MAX_PATH, _TRUNCATE, "%s\\stats.ini", dir) >= 0 &&
            GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) strcpy_s(g_ini, path);
    }
    char language[32] = "auto";
    if (g_host && g_host->configString)
        g_host->configString("plugins\\stats.ini", "localization", "language", language, sizeof(language), "auto");
    language[strcspn(language, " \t;#")] = 0;
    g_language = -1; // an installed language outside this short list: preserve it on save
    for (int i = 0; i < 6; ++i) if (!_stricmp(language, kLanguages[i])) g_language = i;
}

// WritePrivateProfileStringA on Wine rewrites even unrelated sections. Write
// only the edited keys in one pass. Refuse ambiguous,
// binary or over-long lines. No fixed limit on the size of the INI itself.
struct IniEdit { const char* section; const char* key; char value[32]; bool done; };

template<class Emit> bool PatchSettings(FILE* source, IniEdit* edits, int n, Emit emit)
{
    char line[8192];
    const char* section = "";
    auto flush = [&]() {
        for (int i = 0; i < n; ++i)
            if (!edits[i].done && !_stricmp(section, edits[i].section))
            {
                emit("%s=%s\r\n", edits[i].key, edits[i].value);
                edits[i].done = true;
            }
    };
    long long bytes = 0;
    while (fgets(line, sizeof(line), source))
    {
        if (!bytes && !strncmp(line, "\xEF\xBB\xBF", 3)) return false;
        bytes += strlen(line);
        const size_t length = strcspn(line, "\r\n");
        if (strcmp(line + length, "\r\n") && strcmp(line + length, "\n") && !(feof(source) && !line[length])) return false;
        line[length] = 0;
        const char* start = line + strspn(line, " \t");
        if (*start == '[')
        {
            flush();
            section = !_strnicmp(start, "[dashboard]", 11) ? "dashboard" :
                      !_strnicmp(start, "[localization]", 14) ? "localization" : "";
        }
        bool changed = false;
        const char* equals = strchr(start, '=');
        if (equals && *section)
        {
            const char* end = equals;
            while (end > start && (end[-1] == ' ' || end[-1] == '\t')) --end;
            const size_t size = end - start;
            for (int i = 0; i < n; ++i)
            {
                IniEdit& edit = edits[i];
                if (_stricmp(section, edit.section) || strlen(edit.key) != size || _strnicmp(start, edit.key, size)) continue;
                if (edit.done) return false;
                const char* value = equals + 1 + strspn(equals + 1, " \t");
                // Profile reads include inline comments in the value (notably language).
                emit("%.*s%s\r\n", (int)(value - line), line, edit.value);
                changed = edit.done = true;
                break;
            }
        }
        if (!changed) emit("%s\r\n", line);
    }
    flush();
    for (int i = 0; i < n; ++i)
        if (!edits[i].done)
        {
            section = edits[i].section;
            emit("[%s]\r\n", section);
            flush();
        }
    // A NUL in the final unterminated line can otherwise hide bytes from fgets callers.
    return feof(source) && !ferror(source) && bytes == _ftelli64(source);
}

// GRML redirects CreateFile, not renames. Read the redirected copy and finish
// every edit before requesting CREATE_ALWAYS (which also triggers its backup).
bool SaveGrmlSettings(IniEdit* edits, int n)
{
    HANDLE input = CreateFileA(g_ini, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (input == INVALID_HANDLE_VALUE) return false;
    int fd = _open_osfhandle((intptr_t)input, _O_RDONLY | _O_BINARY);
    if (fd < 0) { CloseHandle(input); return false; }
    FILE* source = _fdopen(fd, "rb");
    if (!source) { _close(fd); return false; }
    LARGE_INTEGER size;
    if (!GetFileSizeEx(input, &size) || size.QuadPart < 0 || size.QuadPart > MAXDWORD)
    { fclose(source); return false; }
    // Worst case every byte is LF. Leave room for all missing keys and sections.
    const size_t capacity = 2 * (size_t)size.LowPart + 8192;
    char* data = (char*)VirtualAlloc(NULL, capacity, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!data) { fclose(source); return false; }
    size_t used = 0;
    bool ok = PatchSettings(source, edits, n, [&](const char* fmt, auto... args) {
        if (used == capacity) return;
        int len = _snprintf_s(data + used, capacity - used, _TRUNCATE, fmt, args...);
        used = len < 0 ? capacity : used + len;
    });
    if (fclose(source) || used >= capacity || used > MAXDWORD) ok = false;
    if (ok)
    {
        HANDLE dest = CreateFileA(g_ini, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD written;
        ok = dest != INVALID_HANDLE_VALUE && WriteFile(dest, data, (DWORD)used, &written, NULL) && written == used;
        if (dest != INVALID_HANDLE_VALUE && !CloseHandle(dest)) ok = false;
    }
    VirtualFree(data, 0, MEM_RELEASE);
    return ok;
}

bool SaveSettings()
{
    if (!g_ini[0]) return false;
    IniEdit edits[5 + 2 * _countof(kOptions)] = {};
    int n = 0;
    auto set = [&](const char* key, int value) {
        IniEdit& edit = edits[n++];
        edit.section = "dashboard";
        edit.key = key;
        _snprintf_s(edit.value, sizeof(edit.value), _TRUNCATE, "%d", value);
    };
    set("factory_min_productivity_pct", g_edit.alerts.factoryMinProductivityPct);
    set("worker_missing_warn_pct", g_edit.alerts.workerMissingWarnPct);
    set("click_to_jump", g_edit.clickToJump);
    set("hide_under_construction", g_edit.hideConstruction);
    for (const Option& option : kOptions)
    {
        const DashboardLevels& pair = g_edit.alerts.*option.member;
        set(option.warn, pair.warn);
        set(option.crit, pair.crit);
    }
    if (g_language >= 0)
    {
        IniEdit& edit = edits[n++];
        edit.section = "localization";
        edit.key = "language";
        strcpy_s(edit.value, kLanguages[g_language]);
    }
    if (GetModuleHandleA("grml_runtime.dll")) return SaveGrmlSettings(edits, n);

    // Never partially rewrite a player's INI if the volume fills or a write
    // is refused. The sibling temporary file also keeps replacement atomic.
    char temp[MAX_PATH];
    if (_snprintf_s(temp, MAX_PATH, _TRUNCATE, "%s.%lu.tmp", g_ini, GetCurrentProcessId()) < 0 ||
        !CopyFileA(g_ini, temp, TRUE)) return false;
    const DWORD attributes = GetFileAttributesA(temp);
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY))
    {
        // CopyFile inherited the player's read-only bit. Leave the original alone.
        SetFileAttributesA(temp, attributes & ~FILE_ATTRIBUTE_READONLY);
        DeleteFileA(temp);
        return false;
    }
    FILE *source = NULL, *dest = NULL;
    bool ok = !fopen_s(&source, g_ini, "rb") && !fopen_s(&dest, temp, "wb") &&
        PatchSettings(source, edits, n, [&](const char* fmt, auto... args) { fprintf(dest, fmt, args...); }) && !ferror(dest);
    if (source) fclose(source);
    if (dest && fclose(dest)) ok = false;
    if (ok && MoveFileExA(temp, g_ini, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileA(temp);
    return false;
}

void ApplySettings(bool reset)
{
    if (reset)
    {
        const DashboardThresholds defaults;
        g_edit.alerts.factoryMinProductivityPct = defaults.factoryMinProductivityPct;
        g_edit.alerts.workerMissingWarnPct = defaults.workerMissingWarnPct;
        for (const Option& option : kOptions) g_edit.alerts.*option.member = defaults.*option.member;
        g_edit.hideConstruction = g_edit.clickToJump = 1;
        g_language = 1; // en, as shipped
    }
    else if (!SaveSettings()) { g_status = STATS_TEXT_DASH_WRITE_ERROR; return; }
    // Only a successful Save or an explicit live Reset changes the table.
    // Unknown codes belong to the user's INI; do not silently replace them.
    if (g_language >= 0) StatsSetLanguageOverride(kLanguages[g_language]);
    g_config.alerts = g_edit.alerts;
    g_config.clickToJump = g_edit.clickToJump;
    g_config.hideConstruction = g_edit.hideConstruction;
    g_status = reset ? STATS_TEXT_DASH_RESTORED : STATS_TEXT_DASH_SAVED;
    g_dirty = true;
}

enum { FLOOR_STEP = 1, FIRST_PAIR, LANG_STEP = 14, JUMP_STEP, HIDE_STEP, WORKERS_STEP };
void Adjust(int change)
{
    const int id = abs(change), by = change < 0 ? -1 : 1;
    g_status = STATS_TEXT_DASH_UNSAVED;
    if (id == HIDE_STEP) g_edit.hideConstruction = !g_edit.hideConstruction;
    else if (id == JUMP_STEP) g_edit.clickToJump = !g_edit.clickToJump;
    else if (id == LANG_STEP) g_language = g_language < 0 ? 0 : (g_language + 6 + by) % 6;
    else if (id == WORKERS_STEP)
    {
        int& pct = g_edit.alerts.workerMissingWarnPct;
        pct = (std::max)(0, (std::min)(95, pct + 5 * by));
    }
    else if (id == FLOOR_STEP)
    {
        int& floor = g_edit.alerts.factoryMinProductivityPct;
        floor = (std::max)(0, (std::min)(100, floor + 5 * by));
    }
    else
    {
        const Option& option = kOptions[(id - FIRST_PAIR) / 2];
        const bool fuel = option.label == STATS_TEXT_DASH_RUNWAY;
        DashboardLevels& pair = g_edit.alerts.*option.member;
        int& value = id & 1 ? pair.crit : pair.warn;
        value = (std::max)(1, (std::min)(fuel ? 365 : 100, value + by));
        if (fuel ? pair.crit > pair.warn : pair.crit < pair.warn) (id & 1 ? pair.warn : pair.crit) = value;
    }
}

void DrawSettings(float x, float y, float room)
{
    const float u = g_surface.dpi, step = (std::min)(29.0f * u, (g_y + g_height - y - (34 + VerticalPad(g_height / u)) * u) / 12);
    const float column = (std::min)(150.0f * u, room * 0.235f), left = x + room - column * 2;
    const float button = (std::min)(30 * u, step - 2 * u), height = step - 2 * u;
    auto row = [&](StatsTextId label, int index) {
        y += step;
        if (!(index & 1)) StatsDrawFill(x, y, room, step, kStripe);
        Put(true, x + 4 * u, TextY(y, step), left - x - 8 * u, DB_INK, StatsText(label));
    };
    auto stepper = [&](float at, int id, const wchar_t* value) {
        Control(at + 4 * u, y + u, button, height, L"-", HIT_STEP, true, -id);
        Control(at + column - button - 4 * u, y + u, button, height, L"+", HIT_STEP, true, id);
        Center(at + button + 4 * u, y, column - 2 * button - 8 * u, step, value);
    };
    StatsDrawFill(x, y, room, step, kBand);
    Center(left, y, column, step, StatsText(STATS_TEXT_DASH_FILTER_WARNING));
    Center(left + column, y, column, step, StatsText(STATS_TEXT_DASH_FILTER_CRITICAL));
    for (int i = 0; i < 6; ++i)
    {
        row(kOptions[i].label, i);
        const DashboardLevels& pair = g_edit.alerts.*kOptions[i].member;
        stepper(left, FIRST_PAIR + 2 * i, Number(pair.warn, 0));
        stepper(left + column, FIRST_PAIR + 2 * i + 1, Number(pair.crit, 0));
    }
    row(STATS_TEXT_DASH_FLOOR, 6);
    stepper(left, FLOOR_STEP, Number(g_edit.alerts.factoryMinProductivityPct, 0));
    row(STATS_TEXT_DASH_MISSING_WORKERS, 7);
    stepper(left, WORKERS_STEP, Number(g_edit.alerts.workerMissingWarnPct, 0));
    row(STATS_TEXT_DASH_LANGUAGE, 8);
    stepper(left, LANG_STEP, g_language < 0 ? L"..." : kLanguageLabels[g_language]);
    row(STATS_TEXT_DASH_JUMP, 9);
    Control(left + 4 * u, y + u, column - 8 * u, height, g_edit.clickToJump ? L"[X]" : L"[ ]", HIT_STEP, true, JUMP_STEP);
    row(STATS_TEXT_DASH_HIDE, 10);
    Control(left + 4 * u, y + u, column - 8 * u, height, g_edit.hideConstruction ? L"[X]" : L"[ ]", HIT_STEP, true, HIDE_STEP);
    const float bottom = g_y + g_height - (30 + VerticalPad(g_height / u)) * u, width = (std::min)(172 * u, room * 0.28f);
    Control(x, bottom, width, 24 * u, StatsText(STATS_TEXT_DASH_SAVE), HIT_SAVE, true);
    Control(x + width + 6 * u, bottom, width, 24 * u, StatsText(STATS_TEXT_DASH_RESET), HIT_RESET, true);
    if (g_status != STATS_TEXT_COUNT || !g_inputHooked)
        Center(x + width * 2 + 10 * u, bottom, room - width * 2 - 10 * u, 24 * u,
               StatsText(g_inputHooked ? g_status : STATS_TEXT_DASH_READ_ONLY), DB_INK_CRITICAL);
}

void Click(float x, float y)
{
    const Hit* hit = NULL;
    for (int i = 0; i < g_hitCount; ++i)
        if (Inside(x, y, g_hits[i].x, g_hits[i].y, g_hits[i].width, g_hits[i].height)) hit = &g_hits[i]; // the last lies on top
    if (!hit || (hit->building && hit->loadState != g_context.loadState)) return;
    switch (hit->kind)
    {
    case HIT_STEP: Adjust(hit->value); break;
    case HIT_SAVE: ApplySettings(false); break;
    case HIT_RESET: ApplySettings(true); break;
    case HIT_CLOSE: Close(); break;
    case HIT_TITLE: g_dragging = true; g_dragX = x - g_x; g_dragY = y - g_y; break;
    case HIT_TAB:
        if (g_page || g_detail) g_dirty = true; // reselecting this tab returns to the first page
        if (g_tab != hit->value) { g_tab = hit->value; g_dirty = true; }
        g_page = 0;
        g_detail = g_focus = NULL;
        break;
    case HIT_FILTER:
        g_filter[g_tab] = hit->value;
        g_page = 0;
        g_detail = g_focus = NULL;
        g_focusPending = false;
        g_dirty = true;
        break;
    case HIT_SORT:
        // Large first, small first, and back to the worst first. A name goes from A.
        if (g_sortColumn[g_tab] != hit->value) { g_sortColumn[g_tab] = hit->value; g_sortUp[g_tab] = false; }
        else if (!g_sortUp[g_tab]) g_sortUp[g_tab] = true;
        else { g_sortColumn[g_tab] = -1; g_sortUp[g_tab] = false; }
        g_page = 0;
        g_dirty = true;
        break;
    case HIT_ROW: if (!hit->building) break; g_focus = hit->building; g_focusPending = false; JumpTo(hit->building, hit->loadState); break;
    case HIT_MUTE:
    {
        const Table* table = &g_tables[g_shown];
        if (table->loadState == g_context.loadState && hit->value >= 0 && hit->value < table->count)
        {
            const Row* row = &table->rows[table->order[hit->value]];
            if (row->building == hit->building && row->id[0])
            {
                ToggleMute(row->id);
                g_dirty = true;
            }
        }
        break;
    }
    case HIT_DETAIL_ROW:
        if (g_config.clickToJump && g_cameraKnown && g_detail == hit->building)
            JumpTo(FindDestination(hit->destination), hit->loadState);
        break;
    case HIT_JOBS: g_focus = g_detail = hit->building; g_page = 0; break;
    case HIT_BACK: g_detail = NULL; g_focusPending = g_focus != NULL; break;
    case HIT_PREVIOUS: Turn(-1); break;
    case HIT_NEXT: Turn(1); break;
    }
}

// Natural widths plus an equal share of spare room, with a small gap between controls.
void DrawFilters(float x, float y, float room)
{
    const float u = g_surface.dpi, gap = 4.0f * u;
    const int count = kFilterCount[g_tab];
    const float space = room - (count - 1) * gap;
    float widths[8], total = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        widths[i] = StatsDrawTextWidth(true, StatsText(kFilters[g_tab][i].label)) + u * 8.0f;
        total += widths[i];
    }
    for (int i = 0; i < count; ++i)
    {
        const float width = space >= total ? widths[i] + (space - total) / count : widths[i] * space / total;
        const bool active = g_filter[g_tab] == i;
        const bool over = AddHit(x, y + u * 3.0f, width, u * 21.0f, HIT_FILTER, i);
        StatsDrawFill(x, y + u * 3.0f, width, u * 21.0f, active ? kTitle : over ? kLight : kBand);
        Put(true, x + u * 2.0f, TextY(y + u * 3, u * 21), width - u * 4.0f, active ? DB_INK_TITLE : DB_INK,
            StatsText(kFilters[g_tab][i].label), 1);
        x += width + gap;
    }
}

// A grey field and two inks: generated / collected or flow / demand. Every
// pixel in the field selects the nearest observed point (including a single day).
void Spark(const Trend& trend, const wchar_t* name, float x, float y, float width, float height, const wchar_t** told)
{
    if (!trend.count) return;
    const float u = g_surface.dpi;
    const bool over = g_cursor && !g_dragging && Inside(g_cursorX, g_cursorY, x, y, width, height);
    StatsDrawFill(x, y, width, height, kStripe);
    const float left = x + 5 * u;
    const float dx = (width - 10 * u) / (trend.count > 1 ? trend.count - 1 : 1);
    int selected = 0;
    double peak = 0;
    for (int i = 0; i < trend.count; ++i)
    {
        const Point& p = trend.points[i];
        if (p.a > peak) peak = p.a;
        if (p.b > peak) peak = p.b;
        if (g_cursorX >= left + dx * (i - 0.5f)) selected = i;
    }
    if (!peak) peak = 1;
    const float first = trend.count == 1 ? x + width / 2 : left;
    if (over) StatsDrawFill(first + dx * selected - u / 2, y, u, height, kBorder);
    for (int lane = 0; lane < 2; ++lane)
    {
        const float* ink = lane ? kGreen : kTitle;
        float lastY = 0;
        long long lastDay = -2;
        for (int i = 0; i < trend.count; ++i)
        {
            const Point& p = trend.points[i];
            const double value = lane ? p.b : p.a;
            if (value < 0) continue;
            const float at = first + dx * i;
            const float py = y + height - 4 * u - (float)(value / peak) * (height - 8 * u);
            const long long day = (long long)p.year * 365 + p.day;
            if (day == lastDay + 1) StatsDrawLine(at - dx, lastY, at, py, u * (lane ? 1.25f : 2.5f), ink);
            const float radius = u * (over && i == selected ? 3 : lane ? 1.5f : 2);
            StatsDrawFill(at - radius, py - radius, 2 * radius, 2 * radius, ink);
            lastY = py; lastDay = day;
        }
    }
    if (!over) return;
    const Point& p = trend.points[selected];
    const wchar_t* unit = trend.label == STATS_TEXT_DASH_TREND_FLOW ? L"m3/d" :
        trend.label == STATS_TEXT_DASH_TREND_LOW || trend.label == STATS_TEXT_DASH_TREND_RATE ? L"%" :
        trend.label == STATS_TEXT_DASH_TREND_WASTE ? L"t/d" : trend.unit == STATS_UNIT_ELECTRIC ? L"MWh" :
        trend.unit == STATS_UNIT_HEAT ? L"GJ" : trend.unit == STATS_UNIT_VOLUME ? L"m3" :
        trend.unit == STATS_UNIT_MASS ? L"t" : L"";
    static wchar_t tip[512];
    wchar_t date[96], pair[64] = {};
    StatsDrawDate((long long)p.year * 365 + p.day, date, 96);
    if (p.b >= 0) _snwprintf_s(pair, 64, _TRUNCATE, L" / %.8g %ls", p.b, unit);
    else if (trend.label == STATS_TEXT_DASH_TREND_LOW) wcscpy_s(pair, 64, L" / -");
    _snwprintf_s(tip, 512, _TRUNCATE, L"%ls\n%ls\n%ls: %.8g %ls%ls", name, date, StatsText(trend.label), p.a, unit, pair);
    *told = tip;
}

void DrawBanner(float x, float y, float room, const wchar_t** told)
{
    const Table* table = &g_tables[g_shown];
    const float u = g_surface.dpi;
    wchar_t text[256];
    StatsDrawFill(x, y, room, u * DB_BANNER_H, kBand);
    if (!table->measured)
    {
        Put(true, x, y + u * 13.0f, room, DB_INK_MUTED, StatsText(STATS_TEXT_DASH_TRASH_NONE));
        return;
    }
    const float chart = (std::min)(u * 185, room * 0.25f);
    Spark(table->trash, StatsText(STATS_TEXT_DASH_FILTER_TRASH), x + room - chart, y + u * 3, chart, u * (DB_BANNER_H - 6), told);
    room -= chart + 6 * u;
    StatsFormat(text, 256, STATS_TEXT_DASH_TRASH_TOTAL, Number(table->generated), Number(table->collected));
    // Collected may be a little below on any day. A tenth is a republic that fills up.
    Put(true, x, y + u * 4.0f, room, table->collected < table->generated * 0.9 ? DB_INK_CRITICAL : DB_INK, text);
    StatsFormat(text, 256, STATS_TEXT_DASH_TRASH_FULL, Number(table->overflowing, 0), Number(table->stands, 0));
    if (table->measured < table->stands)
    {
        wchar_t rest[128];
        StatsFormat(rest, 128, STATS_TEXT_DASH_TRASH_UNMEASURED, Number(table->stands - table->measured, 0));
        wcscat_s(text, 256, L"; ");
        wcscat_s(text, 256, rest);
    }
    Put(true, x, y + u * 23.0f, room, table->overflowing ? DB_INK_CRITICAL : DB_INK, text);
}

// The rows of one page and the headings over them. Returns the row under the cursor.
const Row* DrawRows(float x, float y, float room, int rows, const wchar_t** muteTip = NULL)
{
    const float u = g_surface.dpi;
    const Table* table = &g_tables[g_shown];
    static const Layout kTotals = { 4, {
        { STATS_TEXT_DASH_PRODUCERS, 90.0f, true, false }, { STATS_TEXT_DASH_LAST_DAY, 112.0f, true, false },
        { STATS_TEXT_DASH_LAST_WEEK, 112.0f, true, false }, { STATS_TEXT_DASH_LAST_MONTH, 112.0f, true, false } } };
    static const Layout kStations = { 4, {
        { STATS_TEXT_DASH_WAITING, 85.0f, true, false }, { STATS_TEXT_DASH_SERVED, 102.0f, true, false },
        { STATS_TEXT_DASH_ABANDONED, 102.0f, true, false }, { STATS_TEXT_DASH_BUS_FILL, 102.0f, true, false } } };
    Layout columns = Totals() ? kTotals : Civic(STATS_TEXT_DASH_TYPE_STATION) ? kStations : kLayouts[g_tab];
    if (Civic(STATS_TEXT_DASH_TYPE_STAND))
    {
        columns.columns[1].title = STATS_TEXT_DASH_GENERATED;
        columns.columns[2].title = STATS_TEXT_DASH_COLLECTED;
        columns.columns[3].title = STATS_TEXT_DASH_FULL;
    }
    if (Civic(STATS_TEXT_DASH_CONSUMER))
    {
        columns.columns[1].title = g_waterHistory ? STATS_TEXT_DASH_FLOW : STATS_TEXT_DASH_LOW_FLOW;
        columns.columns[2].title = g_waterHistory ? STATS_TEXT_DASH_DEMAND : STATS_TEXT_DASH_QUALITY;
        columns.count = 3;
    }
    const Layout* layout = &columns;
    const bool wide = room >= u * DB_WIDE;
    const bool jobs = g_drillDown && g_tab == DASHBOARD_TAB_LOGISTICS;
    const bool muteCol = g_tab == DASHBOARD_TAB_ALERTS;
    // With room to spare the columns get a fifth more, and the building the rest.
    const bool towns = g_town && !Totals();
    const float grow = wide && !towns ? 1.2f : 1.0f, gap = u * (towns ? 5.0f : 8.0f);
    const float town = towns ? u * (wide ? 112 : 76) : 0;
    float widths[DB_COLUMNS], name = room - (jobs ? u * 64.0f : muteCol ? u * 60.0f : 0.0f);
    for (int i = 0; i < layout->count; ++i)
    {
        widths[i] = layout->columns[i].wide && !wide ? 0.0f : u * layout->columns[i].width * grow;
        if (widths[i] > 0.0f) name -= widths[i] + gap;
    }
    if (towns) name -= town + gap;
    StatsDrawFill(x, y, room, u * DB_HEAD_H, kBand);
    float left = x;
    for (int i = -1; i < layout->count; ++i)
    {
        const float width = i < 0 ? name : widths[i];
        if (!(width > 0.0f)) continue;
        const bool over = AddHit(left, y, width, u * DB_HEAD_H, HIT_SORT, i + 1);
        const bool sorted = g_sortColumn[g_tab] == i + 1;
        if (over || sorted) StatsDrawFill(left, y + u * 2.0f, width, u * (DB_HEAD_H - 4.0f), over ? kLight : kTab);
        Center(left, y, width, u * DB_HEAD_H,
            StatsText(i < 0 ? (Totals() ? STATS_TEXT_DASH_RESOURCE : STATS_TEXT_DASH_COL_BUILDING) : layout->columns[i].title),
            sorted ? DB_INK_CRITICAL : DB_INK);
        left += width + gap;
        if (i == -1 && towns)
        {
            const bool hover = AddHit(left, y, town, u * DB_HEAD_H, HIT_SORT, DB_COLUMNS);
            if (hover) StatsDrawFill(left, y, town, u * DB_HEAD_H, kLight);
            Center(left, y, town, u * DB_HEAD_H, StatsText(STATS_TEXT_DASH_TOWN), g_sortColumn[g_tab] == DB_COLUMNS ? DB_INK_CRITICAL : DB_INK);
            left += town + gap;
        }
    }
    if (muteCol)
        Center(x + room - u * 56.0f, y, u * 56.0f, u * DB_HEAD_H, StatsText(STATS_TEXT_DASH_COL_MUTE));
    y += u * DB_HEAD_H;
    if (!table->count)
    {
        const StatsTextId text = !g_settled || !table->loadState ? STATS_TEXT_DASH_UNSETTLED
            : (g_filter[g_tab] || g_tab == DASHBOARD_TAB_CIVIC) ? STATS_TEXT_DASH_EMPTY_FILTER
            : g_tab == DASHBOARD_TAB_ALERTS ? STATS_TEXT_DASH_HEALTHY : STATS_TEXT_DASH_NOTHING;
        Put(false, x, y + u * DB_ROW_H * (float)rows * 0.4f, room, DB_INK, StatsText(text), 1);
        return NULL;
    }
    const Row* hovered = NULL;
    const float textOffset = TextY(0, u * DB_ROW_H);
    for (int i = 0; i < rows; ++i)
    {
        const int at = g_page * rows + i;
        if (at >= table->count) break;
        const Row* row = &table->rows[table->order[at]];
        const float top = y + u * DB_ROW_H * (float)i, text = top + textOffset;
        const bool over = AddHit(x, top, room, u * DB_ROW_H, HIT_ROW, at, row->building);
        if (over) hovered = row;
        if (over || (g_focus && row->building == g_focus))
            StatsDrawFill(x, top, room, u * DB_ROW_H, kLight);
        else if (i & 1) StatsDrawFill(x, top, room, u * DB_ROW_H, kStripe);
        const float stripe = g_tab == DASHBOARD_TAB_ALERTS ? 9 * u : 0;
        if (stripe) StatsDrawFill(x, top, 5 * u, DB_ROW_H * u, row->tones[0] == TONE_CRITICAL ? kTitle : kAmber);
        PutName(x + stripe, text, name - stripe, row->name);
        left = x + name + gap;
        if (towns)
        {
            Put(true, left, text, town, DB_INK_MUTED, row->town[0] ? row->town : L"-");
            left += town + gap;
        }
        for (int column = 0; column < layout->count; ++column)
        {
            if (!(widths[column] > 0.0f)) continue;
            const float width = widths[column];
            const bool stand = row->type == STATS_TEXT_DASH_TYPE_STAND;
            if (g_tab == DASHBOARD_TAB_ALERTS && column == 0)
            {
                const bool critical = row->tones[0] == TONE_CRITICAL;
                const float w = (std::min)(66 * u, width);
                const float at = left + (width - w) / 2;
                StatsDrawFill(at, top + 2 * u, w, (DB_ROW_H - 4) * u, critical ? kTitle : kAmber);
                Center(at, top, w, DB_ROW_H * u, StatsText(critical ? STATS_TEXT_DASH_CRIT : STATS_TEXT_DASH_WARN), DB_INK_TITLE);
            }
            else if (row->keys[column] >= 0 &&
                     ((g_tab == DASHBOARD_TAB_LOGISTICS && (column == 1 || column == 2)) ||
                      (g_tab == DASHBOARD_TAB_CIVIC && column == 3)))
            {
                wchar_t percent[24];
                if (stand) _snwprintf_s(percent, 24, _TRUNCATE, L"%ls%%", Percent(row->keys[column]).text);
                Bar(left, top, width, row->keys[column], g_tab == DASHBOARD_TAB_CIVIC && row->type != STATS_TEXT_DASH_TYPE_STATION,
                    stand ? percent : row->cells[column]);
            }
            else if (layout->columns[column].title == STATS_TEXT_DASH_COL_LIMIT)
                Center(left, top, width, u * DB_ROW_H, row->cells[column], kInk[row->tones[column] & 3]);
            else Put(true, left, text, width, kInk[row->tones[column] & 3], row->cells[column], layout->columns[column].right ? 2 : 0);
            left += widths[column] + gap;
        }
        if (muteCol && row->id[0])
        {
            const bool isMuted = IsMuted(row->id);
            const float button = x + room - u * 50.0f, bTop = top + u * 2.0f, bH = u * (DB_ROW_H - 4.0f);
            const bool overMute = AddHit(button, bTop, u * 44.0f, bH, HIT_MUTE, at, row->building);
            StatsDrawFill(button, bTop, u * 44.0f, bH, overMute ? kPaper : kTab);
            Center(button, bTop, u * 44.0f, bH, isMuted ? L"[X]" : L"[ ]", isMuted ? DB_INK_CRITICAL : DB_INK);
            if (overMute && muteTip)
                *muteTip = StatsText(isMuted ? STATS_TEXT_DASH_UNMUTE_TIP : STATS_TEXT_DASH_MUTE_TIP);
        }
        wchar_t unused[8];
        if (jobs && g_drillDown(row->building, -1, unused, 8, NULL) >= 0)
        {
            const float button = x + room - u * 56.0f;
            const bool overJobs = AddHit(button, top + u * 2.0f, u * 56.0f, u * (DB_ROW_H - 4.0f), HIT_JOBS, at, row->building);
            StatsDrawFill(button, top + u * 2.0f, u * 56.0f, u * (DB_ROW_H - 4.0f), overJobs ? kPaper : kTab);
            Put(true, button + u * 3.0f, text, u * 50.0f, DB_INK, StatsText(STATS_TEXT_DASH_JOBS), 1);
        }
    }
    return hovered;
}

// Both the detail heading and the footer need the selected building. Resolve
// it once per selection and table; Build clears this cache with the table.
const Row* SelectedRow()
{
    Table* table = &g_tables[g_shown];
    if (!g_focus || !table->count) return NULL;
    if (table->focus != g_focus)
    {
        table->focus = g_focus;
        table->selected = NULL;
        for (int i = 0; i < table->count; ++i)
            if (table->rows[i].building == g_focus)
            {
                table->selected = &table->rows[i];
                if (table->selected->trend.count) break;
            }
    }
    return table->selected;
}

// In a narrow window figures sit on the row below the destination. Keep the
// detail provider's first answer: asking twice might mix two snapshots.
bool DrawDetail(float x, float y, float room, int rows, const wchar_t** told, bool& hasTickets)
{
    const float u = g_surface.dpi;
    // A different building may have been removed between refreshes.
    // Re-index once on a miss, then verify the office itself again.
    if (!Listed(g_detail)) IndexBuildings();
    if (!Eligible(g_detail)) return false;
    static wchar_t first[DB_LINE], text[DB_LINE], whole[DB_LINE];
    first[0] = 0;
    const DoJobTicket* ticket = NULL;
    const int count = g_drillDown ? g_drillDown(g_detail, 0, first, DB_LINE, &ticket) : -1;
    first[DB_LINE - 1] = 0;
    if (count < 0) return false;
    hasTickets = ticket != NULL;
    const int each = wcschr(first, L'\t') && room < u * DB_ONE_ROW && rows > 1 ? 2 : 1, fit = rows / each;
    g_pages = count > fit ? (count + fit - 1) / fit : 1;
    Turn(0);
    const Row* office = SelectedRow();
    const wchar_t* name = office ? office->name : L"";
    StatsDrawFill(x, y, room, u * DB_HEAD_H, kBand);
    const bool tickets = wcschr(first, L'\t') != NULL;
    const float metrics = (std::min)(room, 582 * u);
    const float words = tickets && each == 1 ? room - metrics - 8 * u : room;
    const StatsTextId titles[] = { STATS_TEXT_DASH_CARGO, STATS_TEXT_DASH_AVG, STATS_TEXT_DASH_FILL, STATS_TEXT_DASH_SPLIT, STATS_TEXT_DASH_CYCLE };
    const float widths[] = { metrics - 356 * u, 76 * u, 72 * u, 126 * u, 82 * u };
    if (tickets)
    {
        Center(x, y - u * DB_ROW_H, room, u * DB_ROW_H, name, DB_INK_CRITICAL);
        if (each == 1) Center(x, y, words, u * DB_HEAD_H, StatsText(STATS_TEXT_DASH_ROUTE));
        float at = x + room - metrics;
        for (int j = 0; j < 5; ++j)
        {
            Center(at, y, widths[j], u * DB_HEAD_H, StatsText(titles[j]));
            at += widths[j];
        }
    }
    else Center(x, y, room, u * DB_HEAD_H, name, DB_INK_CRITICAL);
    for (int i = 0; i < fit; ++i)
    {
        const int line = g_page * fit + i;
        if (line >= count) break;
        // Line 0 is there already. To ask for it again is to ask for news, which the count is not of.
        text[0] = 0;
        if (line) g_drillDown(g_detail, line, text, DB_LINE, &ticket);
        else wcscpy_s(text, DB_LINE, first);
        text[DB_LINE - 1] = 0;
        wchar_t* hint = wcschr(text, L'\n');
        if (hint) *hint++ = 0;
        wchar_t* figures = wcschr(text, L'\t');
        if (figures) *figures++ = 0;
        const float top = y + u * (DB_HEAD_H + DB_ROW_H * (float)(i * each)), height = u * DB_ROW_H * (float)each;
        const bool over = ticket ? AddHit(x, top, room, height, HIT_DETAIL_ROW, line, g_detail, ticket) :
            g_cursor && !g_dragging && Inside(g_cursorX, g_cursorY, x, top, room, height);
        ticket = NULL;
        if (over || (i & 1)) StatsDrawFill(x, top, room, height, over ? kLight : kStripe);
        Put(true, x, TextY(top, u * DB_ROW_H), words, DB_INK, text);
        const wchar_t* cargo = L"";
        if (figures)
        {
            wchar_t* fields[6] = { figures };
            int n = 1;
            while (n < 6)
            {
                wchar_t* split = wcschr(fields[n - 1], L'\t');
                if (!split) break;
                *split = 0;
                fields[n++] = split + 1;
            }
            const double fill = n == 6 ? wcstod(fields[5], NULL) : -1;
            const float base = top + height - DB_ROW_H * u;
            float at = x + room - metrics;
            for (int j = 0; j < n && j < 5; ++j)
            {
                if (j == 2 && fill >= 0) Bar(at + u * 4, base, widths[j] - u * 8, fill, false, fields[j]);
                else Center(at + u * 2, base, widths[j] - u * 4, u * DB_ROW_H, fields[j]);
                at += widths[j];
            }
            if (StatsDrawTextWidth(true, fields[0]) > widths[0] - u * 4) cargo = fields[0];
        }
        if (over)
        {
            const bool clipped = StatsDrawTextWidth(true, text) > words;
            _snwprintf_s(whole, DB_LINE, _TRUNCATE, L"%ls%ls%ls%ls%ls", clipped ? text : L"", clipped ? L"\n" : L"",
                         cargo, *cargo ? L"\n" : L"", hint ? hint : L"");
            *told = whole;
        }
    }
    return true;
}

void DrawWindow()
{
    const int rows = Measure();
    const float u = g_surface.dpi, x = g_x + u * DB_PAD_X, room = g_width - u * DB_PAD_X * 2.0f;
    const float pad = VerticalPad(g_height / u) * u;
    const Table* table = &g_tables[g_shown];
    if (!g_detail)
    {
        g_pages = table->count > rows ? (table->count + rows - 1) / rows : 1;
        if (g_focusPending && table->loadState)
        {
            for (int i = 0; i < table->count; ++i)
                if (table->rows[table->order[i]].building == g_focus) { g_page = i / rows; break; }
            g_focusPending = false;
        }
        Turn(0);
    }
    g_hitCount = 0;
    StatsDrawBarrier();
    const bool native = NativeWindowQuad(false, g_x, g_y, g_width, g_height);
    // The baked strip starts at column 13 and fades through 1005. The
    // parchment is asymmetric; the text and buttons retain their own inset.
    const float titleX = g_x + g_width * (13.0f / 1024), titleWidth = g_width * (993.0f / 1024);
    const float titleHeight = u * TitleHeight(g_height / u);
    float y = g_y + TitleTop(g_height);
    if (native) StatsDrawFill(x, y, room, g_y + g_height - pad - y, kPaper);
    else StatsDrawFill(g_x, g_y, g_width, g_height, kPaper);
    StatsDrawFill(titleX, y, titleWidth, titleHeight, kTitle);
    StatsDrawFill(titleX, y + titleHeight - 2 * u, titleWidth, 2 * u, kDark);
    AddHit(titleX, y, titleWidth, titleHeight, HIT_TITLE);
    Center(titleX + u * DB_TITLE_H, y, titleWidth - 2 * u * DB_TITLE_H, titleHeight, StatsText(STATS_TEXT_DASH_TITLE), DB_INK_TITLE, false);
    const float close = x + room - u * DB_TITLE_H;
    // Only the painted button lies above the title hit, not the strip around it.
    const float inset = u * 5.0f, side = u * (DB_TITLE_H - 10.0f);
    const float closeY = y + (titleHeight - side) * 0.5f;
    const bool overClose = AddHit(close + inset, closeY, side, side, HIT_CLOSE);
    StatsDrawFill(close + inset, closeY, side, side, overClose ? kLight : kTab);
    if (!NativeWindowQuad(true, close + inset, closeY, side, side))
        Center(close + inset, closeY, side, side, L"X", DB_INK, false);
    y += titleHeight;
    for (int tab = 0; tab < DASHBOARD_TABS; ++tab)
    {
        const float width = room / (float)DASHBOARD_TABS, left = x + width * (float)tab;
        const bool over = AddHit(left, y, width, u * DB_TABS_H, HIT_TAB, tab);
        StatsDrawFill(left, y, width, u * DB_TABS_H, tab == g_tab ? kPaper : over ? kLight : kTab);
        if (tab == g_tab) StatsDrawFill(left, y, width, 4 * u, kTitle);
        Center(left + 2 * u, y, width - 4 * u, u * DB_TABS_H,
               StatsText((StatsTextId)(STATS_TEXT_DASH_TAB_ALERTS + tab)), tab == g_tab ? DB_INK_CRITICAL : DB_INK);
    }
    y += u * DB_TABS_H;
    if (g_tab == DASHBOARD_TAB_SETTINGS)
    {
        g_pages = 1;
        DrawSettings(x, y + 3 * u, room);
        if (!native) Frame(g_x, g_y, g_width, g_height, u * 1.5f, kBorder);
        g_drawn = true;
        return;
    }
    if (!g_detail) { DrawFilters(x, y, room); y += u * DB_FILTER_H; }
    const Row* hovered = NULL;
    const float list = y + u * (g_detail ? DB_ROW_H : DB_BANNER_H);
    const wchar_t* told = NULL;
    const wchar_t* muteTip = NULL;
    bool hasTickets = false;
    if (g_detail && !DrawDetail(x, list, room, (std::min)(g_config.maxRows, rows + 2), &told, hasTickets))
    {
        g_detail = NULL;
        g_focusPending = g_focus != NULL;
    }
    if (!g_detail)
    {
        hovered = DrawRows(x, list, room, rows, &muteTip);
        if (Civic(STATS_TEXT_DASH_TYPE_STAND) && table->loadState) DrawBanner(x, y, room, &told);
        else if (Totals())
        {
            Put(true, x, y + u * 3, room, DB_INK, StatsText(STATS_TEXT_DASH_FACTORY_DAYS));
            Put(true, x, y + u * 22, room, DB_INK_MUTED, StatsText(STATS_TEXT_DASH_RECORDED));
        }
        else if (hovered && hovered->summary[0]) Put(true, x, y + u * 3.0f, room, DB_INK, hovered->summary);
        else if (g_tab == DASHBOARD_TAB_ALERTS && table->filter == 3 && table->loadState)
        {
            wchar_t text[96];
            StatsFormat(text, 96, STATS_TEXT_DASH_MUTED_COUNT, Number(table->count, 0));
            Put(true, x, y + u * 3.0f, room, DB_INK_MUTED, text);
        }
        else if (g_tab == DASHBOARD_TAB_ALERTS && table->muted > 0 && table->loadState)
        {
            wchar_t text[96];
            StatsFormat(text, 96, STATS_TEXT_DASH_ALERT_COUNT_MUTED, Number(table->critical, 0),
                        Number(table->count - table->critical, 0), Number(table->muted, 0));
            Put(true, x, y + u * 3.0f, room, DB_INK_MUTED, text);
        }
        else if (table->count)
        {
            wchar_t text[96];
            if (g_tab == DASHBOARD_TAB_ALERTS)
                StatsFormat(text, 96, STATS_TEXT_DASH_ALERT_COUNT, Number(table->critical, 0), Number(table->count - table->critical, 0));
            else StatsFormat(text, 96, STATS_TEXT_DASH_BUILDING_COUNT, Number(table->count + table->dropped, 0));
            Put(true, x, y + u * 3.0f, room, DB_INK_MUTED, text);
        }
    }
    // The foot.
    y = g_y + g_height - pad - u * DB_FOOT_H;
    const float button = u * 92.0f, height = u * (DB_FOOT_H - 8.0f), at = y + u * 3.0f;
    wchar_t page[64];
    StatsFormat(page, 64, STATS_TEXT_DASH_PAGE, Number(g_page + 1, 0), Number(g_pages, 0));
    float right = x + room;
    Control(right - button, at, button, height, StatsText(STATS_TEXT_DASH_NEXT), HIT_NEXT, g_page + 1 < g_pages);
    Center(right - button - u * 104.0f, at, u * 96.0f, height, page);
    Control(right - button * 2.0f - u * 112.0f, at, button, height, StatsText(STATS_TEXT_DASH_PREV), HIT_PREVIOUS, g_page > 0);
    const float rest = room - button * 2.0f - u * 124.0f;
    const Row* focus = !g_detail && !Totals() ? SelectedRow() : NULL;
    if (focus && focus->trend.count)
    {
        const float chart = (std::min)(180 * u, rest * 0.51f);
        Put(true, x, TextY(at, height), rest - chart - 6 * u, DB_INK, StatsText(focus->trend.label));
        Spark(focus->trend, focus->name, x + rest - chart, y + 2 * u, chart, u * (DB_FOOT_H - 4), &told);
    }
    else if (g_detail)
    {
        Control(x, at, u * 110.0f, height, StatsText(STATS_TEXT_DASH_BACK), HIT_BACK, true);
        if (hasTickets && g_inputHooked && g_config.clickToJump && g_cameraKnown)
            Put(true, x + 120 * u, at + u * 2.5f, rest - 120 * u, DB_INK_MUTED, StatsText(STATS_TEXT_DASH_JUMP_HINT));
    }
    else if (!g_inputHooked) Put(true, x, at + u * 2.5f, rest, DB_INK_MUTED, StatsText(STATS_TEXT_DASH_READ_ONLY));
    else if (!Totals() && g_config.clickToJump && g_cameraKnown && table->count)
        Put(true, x, at + u * 2.5f, rest, DB_INK_MUTED, StatsText(STATS_TEXT_DASH_JUMP_HINT));
    if (!native) Frame(g_x, g_y, g_width, g_height, u * 1.5f, kBorder);
    g_drawn = true;
    if (muteTip) { told = muteTip; hovered = NULL; }
    else if (hovered) told = RowHint(hovered);
    if (told) DrawTip(told, hovered);
}

// --- Keys and the mouse ------------------------------------------------------------------------------
void Toggle()
{
    if (g_open) Close();
    else { Show(g_config.defaultTab); g_dirty = true; }
    if (g_keyTold[g_open]) return;
    g_keyTold[g_open] = true;
    g_host->log("stats DASHBOARD the key %s the window (told once) thread=%lu", g_open ? "opened" : "closed", GetCurrentThreadId());
}

bool HotkeyFree(const unsigned char* held)
{
    // With Ctrl the game has a use for F7 to F10 of its own (0x329841 to 0x32AB8D). Alt and Shift are
    // left to whoever wants them.
    return !held[0x1D] && !held[0x9D] && !held[0x38] && !held[0xB8] && !held[0x2A] && !held[0x36];
}

// Taken once, a key or a button stays ours until it is let go: the game makes a new press of one that it
// finds held and did not find held before. So also when the window is out of sight, or gone for good.
void KeepTaken(unsigned char* input)
{
    if (g_escapeOurs)
    {
        g_escapeOurs = input[DB_KEY_ESCAPE] != 0;
        input[DB_KEY_ESCAPE] = input[DB_I_PRESSED + DB_KEY_ESCAPE] = 0;
    }
    for (int i = 0; i < DB_BUTTONS; ++i)
    {
        unsigned char* taken = input + DB_I_BUTTONS + i * 2;
        if (!g_buttons[i].ours) continue;
        g_buttons[i].ours = g_buttons[i].held = taken[0] != 0;
        taken[0] = taken[1] = 0;
    }
}

// Nobody sees the window. Where it was, and what was pressed and not yet acted on, is not kept for later.
void OutOfSight()
{
    g_sight.there = false;
    g_mouse = {};
    g_asked = {};
    g_asked.lost = true;
}

bool InterfaceIsOn() { return !g_interfaceKnown || *(g_exeBase + DB_GAME + DB_G_INTERFACE) != 0; }

__declspec(noinline) bool SidebarIsSystemRaw()
{
    unsigned char* panel = *(unsigned char**)(g_exeBase + DB_GAME + DB_G_SIDEBAR);
    if (!panel || !StatsSampleRange(panel + 1, 7)) return false;
    return memcmp(panel + 1, "system", 7) == 0;
}

__declspec(noinline) bool SidebarIsSystem()
{
    __try { return SidebarIsSystemRaw(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool SystemMenuOpen()
{
    if (g_menuActiveKnown && *(g_exeBase + DB_MENU_ACTIVE) != 0) return true;
    if (g_inGameKnown && *(g_exeBase + DB_IN_GAME) == 0) return true;
    if (g_systemMenuKnown && SidebarIsSystem()) return true;
    return false;
}

// Right after the game has read its devices and before anybody looks at them, on the thread that read them and
// under the lock. It only notes what the next frame has to do. True the first time that it may take anything.
__declspec(noinline) bool TakeInput(unsigned char* input)
{
    const bool wasOurs = g_buttons[0].ours; // KeepTaken lets go on the release sample
    KeepTaken(input); // first: nothing below may fail before it
    if (!Running()) return false;
    // Without a frame of the republic there is no window: in the menu, while loading, with the interface
    // switched off. The last of these the game says itself, before the first frame without. Of the others only
    // the time tells: that there was no frame since the last look means nothing.
    const bool live = g_lastFrameMs && g_clock() - g_lastFrameMs <= DB_SIGHT_MS && InterfaceIsOn();
    const bool wasThere = g_sight.there || g_asked.toggle;
    if (!live) OutOfSight();
    const bool menuOpen = SystemMenuOpen();
    if (menuOpen)
    {
        if (wasThere) g_menuClosed = true;
        OutOfSight();
    }
    const bool first = live && !g_inputTold;
    if (first) g_inputTold = true;
    unsigned char* pressed = input + DB_I_PRESSED;
    if (live && !menuOpen && g_hotkeyCode && pressed[g_hotkeyCode] && HotkeyFree(input))
    {
        pressed[g_hotkeyCode] = 0;
        g_asked.toggle = !g_asked.toggle;
    }
    const bool visible = live && g_sight.there && !g_asked.toggle; // or it is about to close
    // Wherever the mouse is: Escape closes the window, as it closes the game's own.
    if (visible && pressed[DB_KEY_ESCAPE])
    {
        g_asked.escape = g_escapeOurs = true;
        input[DB_KEY_ESCAPE] = pressed[DB_KEY_ESCAPE] = 0;
    }

    float cursor[3] = {};
    const bool sample = visible || (live && !g_sight.there && g_asked.toggle);
    if (sample) g_getMouseSolid(input, cursor);
    g_mouse = { sample && _finite(cursor[0]) && _finite(cursor[1]), cursor[0], cursor[1] };
    const bool over = visible && _finite(cursor[0]) && _finite(cursor[1]) &&
                      Inside(cursor[0], cursor[1], g_sight.x, g_sight.y, g_sight.width, g_sight.height);
    bool theirs = false; // a button went down elsewhere and is still held: that drag is the game's
    for (int i = 0; i < DB_BUTTONS; ++i)
    {
        if (g_buttons[i].ours) continue;
        unsigned char* button = input + DB_I_BUTTONS + i * 2;
        const bool held = button[0] != 0, down = held && !g_buttons[i].held;
        g_buttons[i].held = held;
        if (down && over)
        {
            g_buttons[i].ours = true;
            button[0] = button[1] = 0;
            if (i == 0) { g_asked.clicked = true; g_asked.x = cursor[0]; g_asked.y = cursor[1]; }
        }
        else theirs = theirs || held;
    }
    // Keep the press for hit-testing and the motion separately. A whole gesture can fit between two
    // frames; a further look after button-up must move the pointer, not the window.
    if ((wasOurs || g_buttons[0].ours) && g_mouse.valid) g_asked.left = g_mouse;
    float* wheel = (float*)(input + DB_I_WHEEL);
    if (over && !theirs && *wheel != 0.0f)
    {
        if (_finite(*wheel)) g_asked.wheel += *wheel;
        *wheel = 0.0f;
    }
    return first;
}

// Without the input object there is only the key, and it walks through the tabs.
void AskForTheKey()
{
    DWORD process = 0;
    HWND front = GetForegroundWindow();
    if (front) GetWindowThreadProcessId(front, &process);
    const bool down = process == GetCurrentProcessId() && (GetAsyncKeyState(g_config.hotkey) & 0x8000) != 0;
    if (down && !g_hotkeyWasDown)
    {
        g_dirty = true;
        if (!g_open) Show(0);
        else if (g_tab + 1 < DASHBOARD_TABS) Show(g_tab + 1);
        else Close();
    }
    g_hotkeyWasDown = down;
}

// A frame begins with what was asked for, and ends with where the window now is.
bool TakeOver()
{
    const ULONGLONG now = g_clock();
    const DWORD thread = GetCurrentThreadId();
    Asked asked = {};
    bool menuClosed = false;
    AcquireSRWLockExclusive(&g_handover);
    __try
    {
        if (g_lastFrameMs && now - g_lastFrameMs > DB_SIGHT_MS) OutOfSight(); // also when nobody looked meanwhile
        g_lastFrameMs = now;
        g_drawThread = thread;
        menuClosed = g_menuClosed;
        g_menuClosed = false;
        // Even closed, publish the frame heartbeat for the input thread. No
        // panel state, second handover, or drawing on an idle frame.
        if (!g_open && !g_asked.toggle && !g_sight.there)
        {
            g_asked = {};
            return false;
        }
        asked = g_asked;
        g_asked = {};
        g_leftHeld = g_buttons[0].ours;
        g_cursor = g_mouse.valid;
        g_cursorX = g_mouse.x;
        g_cursorY = g_mouse.y;
    }
    __finally { ReleaseSRWLockExclusive(&g_handover); }
    if (asked.lost) g_drawn = g_dragging = false;
    g_left = asked.left;
    g_escape = asked.escape;
    g_clicked = asked.clicked;
    g_clickX = asked.x;
    g_clickY = asked.y;
    g_wheel = asked.wheel;
    if (menuClosed && g_open) Close();
    if (asked.toggle) Toggle();
    return true;
}
void HandOver()
{
    AcquireSRWLockExclusive(&g_handover);
    g_sight = { g_open && g_drawn, g_x, g_y, g_width, g_height };
    ReleaseSRWLockExclusive(&g_handover);
}

// The native arrow was in the game's earlier batch. Flush even the tooltip's text before painting
// ours, since the game prints pending text *after* the hooked EndDraw. No font or texture dependency.
void DrawPointer()
{
    static const char* const arrow[] = {
        "#", "##", "#W#", "#WW#", "#WWW#", "#WWWW#", "#WWWWW#", "#WWWWWW#",
        "#WWWWWWW#", "#WWWWWWWW#", "#WWWWWWWWW#", "#WWWWWWWWWW#", "#WWWWWWWWWWW#",
        "#WWWWWW######", "#WWW#WW#", "#WW##WW#", "#W#  #WW#", "##   #WW#", "#     #WW#",
        "      #WW#", "       ##"
    };
    static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f }, white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    const float u = g_surface.dpi > 1.0f ? g_surface.dpi : 1.0f;
    const float x = floorf(g_cursorX), y = floorf(g_cursorY);
    StatsDrawBarrier();
    // Whole pixels, also at fractional DPI. Clip at the screen, not at the edge of the window.
    for (int row = 0; row < (int)(sizeof(arrow) / sizeof(arrow[0])); ++row)
    {
        const float top = y + floorf(row * u);
        if (top >= g_surface.height) break;
        const float bottom = fminf(g_surface.height, y + floorf((row + 1) * u));
        const char* line = arrow[row];
        for (int i = 0; line[i]; )
        {
            const int start = i;
            const char ink = line[i++];
            while (line[i] == ink) ++i;
            if (ink == ' ') continue;
            const float left = x + floorf(start * u), right = fminf(g_surface.width, x + floorf(i * u));
            if (left < right) StatsDrawFill(left, top, right - left, bottom - top, ink == '#' ? black : white);
        }
    }
}

__declspec(noinline) void DrawFrame()
{
    if (g_open && SystemMenuOpen()) Close();
    if (g_open) Settle();
    if (g_escape)
    {
        if (g_detail) { g_detail = NULL; g_focusPending = g_focus != NULL; }
        else Close();
    }
    const bool clicked = g_clicked;
    const float wheel = g_wheel;
    g_escape = g_clicked = false;
    g_wheel = 0.0f;
    if (!g_open || !StatsDrawBegin(&g_surface)) { g_drawn = false; return; }
    // Read-only mode or the first frame without a sample. Never drive a drag from a second read of
    // the game's mutable input object (or depend on the building tooltip lane being armed).
    if (!g_cursor) g_cursor = StatsCursor(&g_cursorX, &g_cursorY);
    if (!g_drawn || clicked) g_dragging = false;
    if (clicked && g_drawn) Click(g_clickX, g_clickY);
    if (!g_open) return;
    if (g_dragging)
    {
        if (g_left.valid) { g_x = g_left.x - g_dragX; g_y = g_left.y - g_dragY; } // Measure clamps both
        if (!g_leftHeld) g_dragging = false;
    }
    if (wheel != 0.0f) Turn(wheel < 0.0f ? 1 : -1);
    Refresh();
    DrawWindow();
    if (!g_cursor || !OverWindow(g_cursorX, g_cursorY)) return;
    DrawPointer();
    if (g_hoverKnown)
    {
        // The game is about to print what lies behind the window at the cursor.
        *(wchar_t*)(g_exeBase + DB_GAME + DB_G_HOVER_TEXT) = 0;
        *(void**)(g_exeBase + DB_GAME + DB_G_HOVER_BUILDING) = NULL;
    }
}

__declspec(noinline) bool OnFrame()
{
    if (!g_inputHooked) AskForTheKey();
    if (!TakeOver()) return true; // vanilla batch, independent of prior drawing

    const auto start = StatsPerfNow();
    StatsDrawState state;
    StatsDrawKeep(&state);
    __try
    {
        DrawFrame();
        HandOver();
    }
    __finally
    {
        StatsDrawRestore(&state);
        StatsPerfRender(start);
    }
    return StatsDrawBatchIsOpen();
}

// --- The two hooks -----------------------------------------------------------------------------------
// The game's call goes through a slot of ours, with the arguments of EndDraw. It was a call into
// another module, so the caller keeps nothing in a volatile register over it, and the stack is as the
// ABI wants it.
void FrameEndHook(void* panel2d)
{
    bool batch = true; // open, as the game left it
    if (Running() && StatsRenderClaimRenderThread())
    {
        __try { batch = OnFrame(); }
        __except (g_host->faultFilter("stats dashboard", GetExceptionInformation()))
        {
            StandDown("the window");
            batch = StatsDrawBatchIsOpen(); // not after a fault between the two halves of a barrier
        }
    }
    if (batch) (*(t_EndDraw*)(g_exeBase + DB_ENDDRAW_IAT))(panel2d);
}

// Called only under g_handover and SEH. A closed window must still see a
// drag that starts outside, and keep swallowing previously taken buttons
// and Escape until release. A pending toggle can need fresh cursor samples.
__declspec(noinline) bool IdleInput(const unsigned char* input)
{
    static const Button released[DB_BUTTONS] = {};
    static const unsigned char up[DB_BUTTONS * 2] = {};
    return g_inputTold && !g_sight.there && !g_asked.toggle && !g_escapeOurs &&
           !memcmp(g_buttons, released, sizeof(released)) &&
           !input[DB_I_PRESSED + g_hotkeyCode] && !memcmp(input + DB_I_BUTTONS, up, sizeof(up));
}

void RefreshDataHook(void* input, void* window, void* timer)
{
    g_refreshData(input, window, timer);
    if (input != g_exeBase + DB_INPUT) return;
    bool first = false;
    DWORD drawThread = 0;
    __try
    {
        AcquireSRWLockExclusive(&g_handover);
        __try
        {
            if (IdleInput((unsigned char*)input)) g_mouse = {};
            else
            {
                first = TakeInput((unsigned char*)input);
                drawThread = g_drawThread;
            }
        }
        __finally { ReleaseSRWLockExclusive(&g_handover); }
    }
    __except (g_host->faultFilter("stats dashboard input", GetExceptionInformation())) { StandDown("the input"); }
    if (first) g_host->log("stats DASHBOARD input active thread=%lu draw_thread=%lu", GetCurrentThreadId(), drawThread);
}

const unsigned char kFrameEnd[] = {
        0x49, 0x8D, 0x96, 0xD8, 0x31, 0x01, 0x00, 0xE8, 0x81, 0xDF, 0x50, 0x00, 0x48, 0x8D,
        0x0D, 0xEA, 0xD2, 0x6B, 0x00, 0xFF, 0x15, 0x0C, 0x6C, 0x56, 0x00, 0x48, 0x8D, 0x15,
        0x61, 0x1A, 0x5B, 0x00, 0x48, 0x8D, 0x0D, 0x26, 0x62, 0x69, 0x00, 0xFF, 0x15, 0x70,
        0x6B, 0x56, 0x00, 0x40, 0x32, 0xFF,
};
const unsigned char kRefreshCall[] = {
        0x48, 0x8B, 0x15, 0xC2, 0x19, 0x8C, 0x00, 0x4C, 0x8D, 0x05, 0x8B, 0x15, 0x90, 0x00,
        0x48, 0x8D, 0x0D, 0xE4, 0x12, 0x98, 0x00, 0xFF, 0x15, 0x86, 0x44, 0x79, 0x00,
};
const unsigned char kCameraMove[] = {
        0x48, 0x8D, 0x54, 0x24, 0x70, 0xF3, 0x0F, 0x10, 0x8F, 0xB4, 0xBE, 0x00, 0x00, 0x48,
        0x8D, 0x0D, 0xC7, 0x01, 0x69, 0x00, 0xF3, 0x0F, 0x10, 0x87, 0xB8, 0xBE, 0x00, 0x00,
        0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x70, 0xF3, 0x0F, 0x10, 0x8F, 0xBC, 0xBE, 0x00, 0x00,
        0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x78, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x74, 0xFF, 0x15,
        0x9F, 0xD9, 0x50, 0x00, 0xF3, 0x0F, 0x10, 0x87, 0xB4, 0xBE, 0x00, 0x00, 0x48, 0x8D,
        0x55, 0x80, 0xF3, 0x0F, 0x58, 0x87, 0xC0, 0xBE, 0x00, 0x00, 0xF3, 0x0F, 0x10, 0x8F,
        0xB8, 0xBE, 0x00, 0x00, 0x48, 0x8D, 0x0D, 0x7C, 0x01, 0x69, 0x00, 0xF3, 0x0F, 0x58,
        0x8F, 0xC4, 0xBE, 0x00, 0x00, 0xF3, 0x0F, 0x11, 0x45, 0x80, 0xF3, 0x0F, 0x10, 0x87,
        0xBC, 0xBE, 0x00, 0x00, 0xF3, 0x0F, 0x58, 0x87, 0xC8, 0xBE, 0x00, 0x00, 0xF3, 0x0F,
        0x11, 0x4D, 0x84, 0xF3, 0x0F, 0x11, 0x45, 0x88, 0xFF, 0x15, 0x47, 0xD9, 0x50, 0x00,
        0x45, 0x33, 0xC0, 0x48, 0x8D, 0x0D, 0x45, 0x01, 0x69, 0x00, 0x33, 0xD2, 0xFF, 0x15,
        0x25, 0xD9, 0x50, 0x00,
};
const unsigned char kInterface[] = { 0x41, 0x80, 0xBE, 0xFC, 0x0F, 0x00, 0x00, 0x00 };
const unsigned char kSidebarName[] = { 0x4C, 0x8D, 0x1D, 0x71, 0x1E, 0x59, 0x00 };
const unsigned char kSidebarText[] = { 0x73, 0x79, 0x73, 0x74, 0x65, 0x6D, 0x00 }; // "system"
const unsigned char kSidebarStore[] = { 0x49, 0x89, 0x8E, 0xF0, 0xC6, 0x00, 0x00 };
const unsigned char kMenuActive[] = { 0x44, 0x38, 0x35, 0x2C, 0x01, 0x8C, 0x00 };
const unsigned char kInGame[] = { 0x44, 0x38, 0x35, 0xCF, 0x13, 0x8C, 0x00 };
const unsigned char kHoverText[] = { 0x66, 0x41, 0x83, 0xBC, 0x46, 0x40, 0xD6, 0x00, 0x00, 0x00 };
const unsigned char kHoverBuilding[] = { 0x49, 0x83, 0xBE, 0x48, 0xF6, 0x00, 0x00, 0x00 };

bool Matches(DWORD rva, const unsigned char* bytes, size_t size)
{
    return Readable(g_exeBase + rva, size) && memcmp(g_exeBase + rva, bytes, size) == 0;
}
#define MATCHES(rva, bytes) Matches(rva, bytes, sizeof(bytes))

// The getters of the input and the camera are one instruction each, which names the field.
bool Exported(const char* name, const unsigned char* bytes, size_t size)
{
    void* code = g_host->engineModule ? (void*)GetProcAddress((HMODULE)g_host->engineModule, name) : NULL;
    return code && Readable(code, size) && memcmp(code, bytes, size) == 0;
}
bool Getter(const char* name, unsigned char field, unsigned char page)
{
    const unsigned char code[] = { 0x0F, 0xB6, 0x81, field, page, 0x00, 0x00, 0xC3 }; // movzx eax,[rcx+field]; ret
    return Exported(name, code, sizeof(code));
}
bool InputIsKnown()
{
    static const unsigned char kHeld[] = { 0x48, 0x63, 0xC2, 0x0F, 0xB6, 0x04, 0x08, 0xC3 };
    static const unsigned char kPressed[] = { 0x48, 0x63, 0xC2, 0x0F, 0xB6, 0x84, 0x08, 0x00, 0x01, 0x00, 0x00, 0xC3 };
    static const unsigned char kRelative[] = { 0x8B, 0x81, 0x28, 0x03, 0x00, 0x00, 0x89, 0x02, 0x8B, 0x81, 0x2C, 0x03,
                                               0x00, 0x00, 0x89, 0x42, 0x04, 0x8B, 0x81, 0x30, 0x03, 0x00, 0x00 };
    return Getter("?GetMouseLeftDown@C3D_INPUT@@QEAA_NXZ", 0x00, 0x03) && Getter("?GetMouseLeftPress@C3D_INPUT@@QEAA_NXZ", 0x01, 0x03) &&
           Getter("?GetMouseRightDown@C3D_INPUT@@QEAA_NXZ", 0x02, 0x03) && Getter("?GetMouseRightPress@C3D_INPUT@@QEAA_NXZ", 0x03, 0x03) &&
           Getter("?GetMouseMiddleDown@C3D_INPUT@@QEAA_NXZ", 0x04, 0x03) && Getter("?GetMouseMiddlePress@C3D_INPUT@@QEAA_NXZ", 0x05, 0x03) &&
           Exported("?GetKeyDown@C3D_INPUT@@QEAA_NH@Z", kHeld, sizeof(kHeld)) &&
           Exported("?GetKeyPress@C3D_INPUT@@QEAA_NH@Z", kPressed, sizeof(kPressed)) &&
           Exported("?GetMouseRelative@C3D_INPUT@@QEAA?AVC3DVECTOR3@@XZ", kRelative, sizeof(kRelative));
}

bool InstallFrameEnd()
{
    unsigned char* site = g_exeBase + DB_FRAME_ENDDRAW;
    if (!MATCHES(DB_FRAME_CHECK, kFrameEnd) || site + 6 + *(int*)(site + 2) != g_exeBase + DB_ENDDRAW_IAT ||
        !Readable(g_exeBase + DB_ENDDRAW_IAT, sizeof(void*)) || !*(void**)(g_exeBase + DB_ENDDRAW_IAT)) return false;
    // It stays an indirect call. One write of four bytes in one cache line sends it through our slot.
    static_assert(((DB_FRAME_ENDDRAW + 2) & 63) <= 60, "the displacement crosses a cache line");
    unsigned char* slot = g_host->allocNear(site, 16);
    if (!slot) return false;
    *(void**)slot = (void*)FrameEndHook;
    const long long displacement = slot - (site + 6);
    if (displacement < -0x7FFFFFFFLL || displacement > 0x7FFFFFFFLL) return false;
    DWORD protection = 0, ignored = 0;
    if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &protection)) return false;
    InterlockedExchange((volatile LONG*)(site + 2), (LONG)displacement);
    FlushInstructionCache(GetCurrentProcess(), site, 6);
    VirtualProtect(site, 6, protection, &ignored);
    return true;
}

bool InstallInput()
{
    if (!MATCHES(DB_REFRESH_CHECK, kRefreshCall) || !InputIsKnown() || !Readable(g_exeBase + DB_GETSOLID_IAT, sizeof(void*)) ||
        !*(void**)(g_exeBase + DB_GETSOLID_IAT)) return false;
    g_getMouseSolid = *(t_GetMouseSolid*)(g_exeBase + DB_GETSOLID_IAT);
    return g_host->patchIat(g_host->exeModule, "C3DDLL64.dll", "?RefreshData@C3D_INPUT@@QEAAXPEAUHWND__@@PEAVC3D_TIMER@@@Z",
                            (void*)RefreshDataHook, (void**)&g_refreshData, "stats dashboard input") != 0 && g_refreshData;
}

bool CameraIsKnown()
{
    static const unsigned char kPosition[] = { 0x8B, 0x81, 0x80, 0x00, 0x00, 0x00, 0x89, 0x02 };
    static const unsigned char kFront[] = { 0x8B, 0x81, 0xB0, 0x00, 0x00, 0x00, 0x89, 0x02 };
    const DWORD slots[] = { DB_SETPOSITION_IAT, DB_SETLOOKAT_IAT, DB_CALCULATE_IAT };
    for (DWORD slot : slots)
        if (!Readable(g_exeBase + slot, sizeof(void*)) || !*(void**)(g_exeBase + slot)) return false;
    return MATCHES(DB_CAMERA_CHECK, kCameraMove) &&
           Exported("?ViewGetPosition@C3D_CAMERA@@QEAA?AVC3DVECTOR3@@XZ", kPosition, sizeof(kPosition)) &&
           Exported("?ViewGetFrontVector@C3D_CAMERA@@QEAA?AVC3DVECTOR3@@XZ", kFront, sizeof(kFront));
}

// The code DirectInput has for a Windows key: the scan code, and 0x80 on top for an extended key.
int KeyCode(int key)
{
    const UINT scan = MapVirtualKeyA((UINT)key, 4 /* MAPVK_VK_TO_VSC_EX */);
    int code = (int)(scan & 0x7F);
    if (code && (scan & 0xFF00) == 0xE000) code |= 0x80;
    if (!code && key >= VK_F1 && key <= VK_F10) code = 0x3B + key - VK_F1;
    return code;
}

bool TakeMemory()
{
    for (int i = 0; i < 2; ++i)
    {
        if (!g_tables[i].rows) g_tables[i].rows = (Row*)calloc(DB_ROWS, sizeof(Row));
        if (!g_tables[i].order) g_tables[i].order = (unsigned short*)calloc(DB_ROWS, sizeof(unsigned short));
        if (!g_tables[i].rows || !g_tables[i].order) return false;
    }
    return true;
}
} // namespace Dash

void DashboardInit(const TsmHost* host, unsigned char* exeBase, const DashboardConfig* config)
{
    using namespace Dash;
    InterlockedExchange(&g_state, 0);
    Dash::g_host = host;
    Dash::g_exeBase = exeBase;
    g_config = *config;
    if (g_config.maxRows < 4) g_config.maxRows = 4;
    if (g_config.maxRows > 40) g_config.maxRows = 40;
    if (g_config.defaultTab < 0 || g_config.defaultTab >= DASHBOARD_TABS) g_config.defaultTab = 0;
    if (g_config.hotkey < 1 || g_config.hotkey > 254) g_config.hotkey = VK_F8;
    g_inputHooked = g_hoverKnown = g_interfaceKnown = g_systemMenuKnown = g_menuActiveKnown = g_inGameKnown = g_cameraKnown = false;
    g_hotkeyCode = KeyCode(g_config.hotkey);
    PrepareSettings();
    Close();
    Forget();
    g_placed = g_leftHeld = g_keyTold[0] = g_keyTold[1] = false;
    AcquireSRWLockExclusive(&g_handover);
    g_lastFrameMs = 0;
    g_drawThread = 0;
    g_sight = {};
    g_mouse = {};
    g_asked = {};
    memset(g_buttons, 0, sizeof(g_buttons));
    g_escapeOurs = g_menuClosed = g_inputTold = false;
    ReleaseSRWLockExclusive(&g_handover);
    memset(&g_context, 0, sizeof(g_context));
    for (int tab = 0; tab < DASHBOARD_TABS; ++tab) { g_filter[tab] = 0; g_sortColumn[tab] = -1; g_sortUp[tab] = false; }
}

bool DashboardInstall(void)
{
    using namespace Dash;
    if (!Dash::g_host || !g_config.enabled || !g_config.context)
    {
        if (Dash::g_host) Dash::g_host->log("stats DASHBOARD off - nothing of the game is touched for it");
        return false;
    }
    if (!TakeMemory() || !InstallFrameEnd())
    {
        InterlockedExchange(&g_state, -1);
        Dash::g_host->log("stats DASHBOARD REFUSED at exe+0x%X - no window, the building panels go on", DB_FRAME_ENDDRAW);
        return false;
    }
    g_hoverKnown = MATCHES(DB_HOVER_TEXT_CHECK, kHoverText) && MATCHES(DB_HOVER_BUILDING_CHECK, kHoverBuilding);
    g_interfaceKnown = MATCHES(DB_INTERFACE_CHECK, kInterface);
    g_systemMenuKnown = MATCHES(DB_SIDEBAR_NAME_CHECK, kSidebarName) &&
                        MATCHES(DB_SIDEBAR_NAME, kSidebarText) &&
                        MATCHES(DB_SIDEBAR_STORE_CHECK, kSidebarStore) &&
                        Dash::Readable(Dash::g_exeBase + DB_GAME + DB_G_SIDEBAR, sizeof(void*));
    g_menuActiveKnown = MATCHES(DB_MENU_ACTIVE_CHECK, kMenuActive) &&
                        Dash::Readable(Dash::g_exeBase + DB_MENU_ACTIVE, 1);
    g_inGameKnown = MATCHES(DB_IN_GAME_CHECK, kInGame) &&
                    Dash::Readable(Dash::g_exeBase + DB_IN_GAME, 1);
    g_cameraKnown = CameraIsKnown();
    g_inputHooked = InstallInput();
    InterlockedExchange(&g_state, 1);
    Dash::g_host->log("stats DASHBOARD overlay installed at exe+0x%X hotkey_vk=0x%02X key_code=0x%02X max_rows=%d default_tab=%d "
                      "click_swallow=%d cursor_texts=%d click_to_jump=%d system_menu=%d",
                      DB_FRAME_ENDDRAW, g_config.hotkey, g_hotkeyCode, g_config.maxRows, g_config.defaultTab, g_inputHooked,
                      g_hoverKnown, g_config.clickToJump && g_cameraKnown,
                      g_systemMenuKnown && g_menuActiveKnown && g_inGameKnown);
    if (!g_inputHooked)
        Dash::g_host->log("stats DASHBOARD click swallow REFUSED - the window can be read, takes no clicks, and its key "
                          "walks through the tabs");
    if (g_config.clickToJump && !g_cameraKnown)
        Dash::g_host->log("stats DASHBOARD click_to_jump REFUSED - the camera of this build is not the one it knows");
    return true;
}

int DashboardState(void) { return (int)InterlockedCompareExchange(&Dash::g_state, 0, 0); }
bool DashboardIsOpen(void) { return Dash::Running() && Dash::g_open; }

void DashboardNoteFactoryDay(long long loadState, int logicalId, int generation, const char* definition,
                             const StatsRenderDailyFrame* day)
{
    if (Dash::g_config.enabled && loadState && day) Dash::NoteFactoryDay(loadState, logicalId, generation, definition, day);
}

void DashboardOpenForBuilding(void* building, int tab)
{
    using namespace Dash;
    if (!Running()) return;
    Show(tab);
    g_dirty = true;
    Settle(); // it is a building of the republic there is now
    if (!g_settled) return;
    g_focus = building;
    g_focusPending = building != NULL;
    if (g_filter[g_tab]) { g_filter[g_tab] = 0; g_dirty = true; }
    if (g_drillDown && g_tab == DASHBOARD_TAB_LOGISTICS) g_detail = building; // back to the list if it knows nothing of it
}

// No stored game pointers, including on replay. Restrict the lookup to this office's
// current assignments, under the same bound and validity check as ReadDestinations.
void DashboardJobLabel(const void* office, const char* definition, int x, int z, wchar_t (&out)[128])
{
    __try
    {
        const unsigned char* at = (const unsigned char*)office;
        const unsigned char* const* list = *(const unsigned char* const**)(at + PF_B_ASSIGNMENTS_BEGIN);
        const size_t bytes = *(ULONG_PTR*)(at + PF_B_ASSIGNMENTS_END) - (ULONG_PTR)list;
        if (list && !(bytes % sizeof(void*)) && bytes / sizeof(void*) <= 1024)
            for (size_t i = 0; i < bytes / sizeof(void*); ++i)
            {
                const unsigned char* assignment = list[i];
                if (!assignment || !assignment[PF_A_VALID]) continue;
                const unsigned char* building = *(const unsigned char**)(assignment + PF_A_BUILDING);
                if (!building || building[PF_B_DEMOLISHED]) continue;
                char live[LANE_DEFINITION_CAPACITY];
                int qx, qz;
                if (PanelReadPlace(building, live, &qx, &qz) && qx == x && qz == z &&
                    !strcmp(live, definition) && Dash::CustomName(building, out)) return;
            }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    StatsBuildingLabel(definition, out, _countof(out));
}

void DashboardSetDrillDown(DashboardDrillDown source) { Dash::g_drillDown = source; }
void DashboardSetTownLookup(DashboardTownLookup source) { Dash::g_town = source; }
void DashboardSetEmptyTargets(DashboardEmptyTargets source) { Dash::g_targets = source; }
void DashboardSetWaterConsumers(DashboardWaterConsumers source, DashboardWaterHistory history)
{
    Dash::g_consumers = source;
    Dash::g_waterHistory = history;
}
