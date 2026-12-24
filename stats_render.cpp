// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Render-thread-only factory-panel additions for the stats plugin.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "tsm_abi.h"
#include "stats_render.h"
#include "stats_sample_range.h"
#include "stats_index.h"
#include "stats_font_bounds.h"
#include "stats_localization.h"
#include "stats_wrap.h"
#include "stats_features.h"
#include "time_axis_format.h"
#if STATS_FEAT_HEAT_PROBE
#include "heat_probe.h"
#endif
#if STATS_FEAT_HEAT_HISTORY
#include "heat_history.h"
#endif
#include "storage_history.h"
#include "station_history.h" // STATION_FLOW_* names for the flow-history section
#include "history_binning.h"
#include "mine_history.h"    // MineRenderBuilding for the extraction lane
#if STATS_FEAT_WATER
#include "water_history.h"
#include "water_probe.h"
#endif
#include "panel_families.h"
#include "do_job_tickets.h"
#include "stats_dashboard.h"

// Every P_* RVA, prologue and W_*/T_* offset below is pinned to the 2026-11-24
// SOVIET64.exe (SHA-256 3EB4649C...); see RVA_UPDATE_20261124.md. Instruction
// addresses that comments in this file cite as evidence (0x6Exxxx/0x6Fxxxx and
// the like) are still those of the previous build's reverse-engineering notes.
#define P_FACTORY_PANEL_RVA  0x7D74D0
// Shared per-window base, called (game, window) by the open-window renderer from
// 69 sites before any per-type builder. Diagnostic observer only - see
// WindowBaseObserverHook / StatsRenderNoteWindowSubject.
#define P_WINDOW_BASE_RVA    0x72EDE0
#define P_FONTMANAGER        0x9E0FC0
#define P_PANEL_FONT         0x9DF338
#define P_AXIS_FONT          0x9DF330
#define P_DPI                0x9DC08C
#define P_PANEL2D            0xA08070
#define P_GRAPH_SEGMENT      0x3280C0
#define P_RENDER_CONTEXT     0xA2A168
#define P_RENDER_STATE       0xA34DC8
#define P_WHITE_TEXTURE      0xA29F98
#define P_PANEL_DRAW_IAT     0x8B1900
#define P_EXPAND_CONTROL     0x72AAF0
#define P_MOUSE_GETSOLID_IAT 0x8B1908  // C3D_INPUT::GetMouseSolid import (cursor Vector3)
#define P_MOUSE_OBJECT       0xA9EC50  // native C3D_INPUT instance (the `this` for GetMouseSolid)
// The game's own compositing barrier (see TOOLTIP_TOPLAYER_RE.md): the three
// imports it calls at 0x6EB529 / 0x6EB53D / 0x6EB54F, plus the "Basic" technique
// name it passes. SetClipping is resolved as a version pin only (never called -
// the tooltip stays inside the panel, so widening the scissor buys us nothing and
// could only leak state).
#define P_PANEL2D_ENDDRAW_IAT   0x8B1998  // ?EndDraw@C3D_PANEL2D@@QEAAXXZ
#define P_FONTMGR_PRINTALL_IAT  0x8B1910  // ?PrintAllTexts@C3D_FONTMANAGER@@QEAAXPEAD@Z
#define P_PANEL2D_BEGINDRAW_IAT 0x8B19B8  // ?BeginDraw@C3D_PANEL2D@@QEAAXPEBD_N@Z
#define P_PANEL2D_SETCLIP_IAT   0x8B1BF0  // ?SetClipping@C3D_PANEL2D@@QEAAXMMMM@Z
// The EndDraw call every open window's draw ends in, whatever drew it: FUN 0x71F8E0 jumps to
// 0x72138D from every branch, with the window in RBX and the game in RDI. The bytes checked
// before it is touched start at the last branch, `mov rdx,rbx; mov rcx,rdi; call 0x84D720`,
// and end after `call BeginDraw`.
#define P_WINDOW_ENDDRAW        0x721394  // FF 15 rel32 -> P_PANEL2D_ENDDRAW_IAT
#define P_WINDOW_ENDDRAW_CHECK  0x721382
#define P_PRINTLEFT_NOARG_IAT   0x8B26C0  // ?PrintLeftUnicodeNoArg@C3D_FONTMANAGER@@…
#define P_BASIC_TECHNIQUE       0x93511C  // ASCII "Basic" (the exact pointer 0x6EB52F passes)

#define B_TYPEDESC           0x318
#define B_COMPLETION         0x604
#define T_BUILDING_TYPE      0x368
#define T_BUILDING_SUBTYPE   0x36C
#define FACTORY_TYPE         6
#define HEAT_PLANT_TYPE      70

#define W_CLOSING            0x00       // byte; the renderer skips every builder (0x7202CE)
#define W_HIDDEN             0x01
#define W_X                  0x04
#define W_Y                  0x08
// f32 DRAWN FRAME WIDTH. Single writer 0x7288D7 (= DPI * a per-(mode,kind) constant, 665 for a
// building's window, mode 2: 0x726313 and 0x726C63). C3D_PANEL2D::Draw puts the frame's corners
// half of it to either side of +0x04 (C3DDLL64 0xBB46C..0xBB494), so the frame is
//     [(+0x04) - (+0x620)/2, (+0x04) + (+0x620)/2]
// and NOT what starts at +0x04; see WindowFrameX. In mode 2 the content offset +0x28 is DPI*-305
// (0x724C69). For what a row leaves free on the right the game writes
// (+0x04) + (+0x28) + (+0x620) - DPI*130 (0x6F63F6..0x6F6414 of the August build).
// NOT +0x24: that is a per-window elapsed-TIME accumulator - 0x6EB7E0 calls the IAT
// import 0x8B1030 = C3DDLL64!C3D_TIMER::PowerTime and 0x6EB7EC/0x6EB7F1 does
// "+0x24 += PowerTime(...)" every frame, unconditionally (compared to 0.35f at
// 0x6EB7BD, reset at 0x6EB7C6). Reading +0x24 as a width anchored the factory
// sparkline to a clock, so it drifted right the longer a panel stayed open. The
// "625.7" that once looked like a plausible width was just the timer's value at
// sample time. See SPARKLINE_GEOMETRY_DIAG.md and STATION_WINDOW_GEOMETRY_RE.md.
// There is no horizontal clipping anywhere in this game (C3D_PANEL2D::SetClipping
// takes top/bottom/scroll/resolutionY only), so a wrong X is never contained.
#define W_WIDTH              0x620
#define W_OFFX               0x28
#define W_OFFY               0x2C
#define W_PAGE               0x23C      // int32; 0 is the building's own page (0x7209D1)
#define W_BUILDING           0x240
#define W_SUBJECT_KIND       0x248      // int32; 0 when +0x240 is a building (0x7205CF)
#define W_BOTTOM             0x250
// Measure-pass detector. 0x6EA18F..0x6EA1CD reads
//   really = !(window+0x5F4 != 0 && window+0x34 != 9)
// and feeds it to C3D_FONTMANAGER::SetReallyRender AND C3D_PANEL2D::SetReallyRender;
// 0x6EB7E6 decrements the +0x5F4 dword once per frame until it reaches 0. While
// really == false the frame is a layout/measure pass and must NOT be composited
// early - that is the one runtime hazard of running the barrier ourselves.
#define W_MEASURE_TICKS      0x5F4      // int32 countdown, non-zero = measure pass
#define W_WINDOW_KIND        0x34       // int32; kind 9 renders for real even while counting
#define W_WINDOW_MODE        0x24C      // int32; picks the per-window height ceiling +0x628

#define PANEL_LABEL_COLOUR   0xFF95332Eu
#define PANEL_DATA_COLOUR    0xFF3A291Fu
#define PANEL_AXIS_COLOUR    0xFF695040u
#define PANEL_DATE_COLOUR    0xFF8A6C52u

// Entries in the shared warm-cream lane palette used by the station sections.
#define STATION_LANE_COLOURS    5
// --- Station block vertical metrics (all DPI-scaled) --------------------------
// These are the ONLY heights in the station layout. The planner sums exactly
// these constants and the draw pass claims exactly these constants through
// StationReserve(), so "what was planned" and "what is drawn" cannot drift apart.
#define STATION_H_TITLE        28.0f  // "Station history" block title row
#define STATION_H_CONTROLS    148.0f  // date-range control block (DrawDateRangeControls)
#define STATION_H_TITLE_GAP    12.0f  // gap under the title/controls before section 1
#define STATION_H_HEADER       34.0f  // section header row (expand control + title)
#define STATION_H_SUBTITLE     22.0f  // one axis-font subtitle line
#define STATION_H_SUMMARY      26.0f  // one summary row (Avg travel / Avg bus fill)
#define STATION_H_LANE_LABEL   26.0f  // lane label row, above the graph rect
#define STATION_H_GRAPH        62.0f  // graph rect height inside a lane
#define STATION_H_LANE_GAP     24.0f  // blank below a lane's graph rect
// One complete lane = label row + graph rect + trailing gap. Derived, never typed
// twice, so the per-lane stride the planner counts is the stride the draw uses.
#define STATION_H_LANE   (STATION_H_LANE_LABEL + STATION_H_GRAPH + STATION_H_LANE_GAP)
#define STATION_H_LANE_AXIS    28.0f  // shared time-axis footer under the last lane
#define STATION_H_SECTION_GAP  10.0f  // between two top-level sections
#define STATION_H_SUBGROUP_GAP  8.0f  // between two nested sub-sections
#define STATION_H_NOTICE       24.0f  // the "+N more" truncation line
#define STATION_H_NOTICE_GAP    8.0f  // blank row above the "+N more" line
#define STATION_H_BLOCK_PAD     6.0f  // trailing pad under the whole block
#define STATION_INDENT         22.0f  // nested sub-section indent
#define STATION_MAX_LANES         8   // sanity cap; the height budget is the real limit
#define RENDER_FACTORY_CAPACITY 64
#define RENDER_SERIES_CAPACITY  STATS_RENDER_FACTORY_CAPACITY // one compact series each
#define RENDER_HISTORY_DAYS     STATS_RENDER_HISTORY_DAYS
#define STATS_DRAW_FULL_POLYLINE 1 // Enabled after the one-segment runtime gate passed.
#define GRAPH_LADDER_LOG_CAP 64

typedef void (*t_FactoryPanel)(void*, void*, void*);
typedef void (*t_PrintLeftUnicode)(void*, void*, float, float, unsigned long,
                                   const wchar_t*, ...);
// Non-varargs text queue: a '%' in tooltip prose can never be read as a specifier.
typedef void (*t_PrintLeftUnicodeNoArg)(void*, void*, float, float, unsigned long,
                                        const wchar_t*);
// The three calls that make up one compositing barrier.
typedef void (*t_PanelEndDraw)(void* panel);
typedef void (*t_PrintAllTexts)(void* fontManager, const char* technique);
typedef void (*t_PanelBeginDraw)(void* panel, const char* technique, bool reallyRender);
typedef void (*t_PanelSetClipping)(void* panel, float top, float bottom, float scroll, float height);
// C3DRECT is 4 x int32 {left, top, right, bottom} (DLL 0x1E557 stores it that way).
struct C3DRECT { int left, top, right, bottom; };
// C3D_BITMAP_FONT vtable slot 10 (byte +0x50), DLL 0x1E700. MSVC hidden struct
// return: this=RCX, out buffer=RDX, x=XMM2, y=XMM3, text = 5th arg slot. Verified
// against the callee itself (`mov r8,[rsp+0x8d0]` at DLL 0x1E726 == arg5).
typedef C3DRECT* (*t_CalcRectLeftUnicodeNoArg)(void* font, C3DRECT* out,
                                               float x, float y, const wchar_t* text);

struct C3DColor { float r, g, b, a; };

struct ChartControlTheme
{
    C3DColor fill;
    C3DColor selectedFill;
    C3DColor border;
    C3DColor selectedBorder;
    C3DColor highlight;
    C3DColor shadow;
    unsigned long text;
    unsigned long selectedText;
};

static const C3DColor kCrimson = { 0.584f, 0.200f, 0.180f, 1.0f };
static const C3DColor kParchment = { 0.957f, 0.929f, 0.878f, 1.0f };
static const C3DColor kPanelBand = { 0.925f, 0.890f, 0.820f, 1.0f };
static const C3DColor kPanelBorder = { 0.541f, 0.424f, 0.322f, 1.0f };
static const ChartControlTheme kChartControlTheme = {
    kParchment, kCrimson, kPanelBorder, kPanelBorder,
    { 1.00f, 0.97f, 0.90f, 0.70f },
    { 0.35f, 0.24f, 0.14f, 0.55f },
    PANEL_DATA_COLOUR,
    0xFFF4EDE0u,
};

static void FormatCompactOrdinalDate(long long ordinal, wchar_t* text, size_t capacity);
static void DrawTimeAxis(const StatsRenderDailyFrame* frames, int count, void* font,
                         float x, float y, float width, float dpi, bool labels);
static void* AxisFontOr(void* fallback);

// --- The shared hover-tooltip engine (one engine, three panels) ----------------
// The station panel proved the whole mechanism (native cursor -> content-space
// transform -> per-lane rect hit-test -> compositing-barrier box). Storage and
// factory reuse the SAME code through these three entry points; only the copy
// table differs, selected by domain. The bodies live next to the station block
// (they need the scroll/visible-band helpers declared further down), so they are
// forward-declared here for the storage and factory draws that come first.
#define TT_DOMAIN_STATION 0
#define TT_DOMAIN_STORAGE 1
#define TT_DOMAIN_FACTORY 2
#define TT_DOMAIN_MINE    3
#define TT_DOMAIN_HEAT    4
#define TT_DOMAIN_WATER   5
#define TT_DOMAIN_POWER   6 // the eight families of panel_families.h, in their order
#define TT_DOMAIN_SERVICE 7
#define TT_DOMAIN_FARM    8
#define TT_DOMAIN_OFFICE  9
#define TT_DOMAIN_TRASH   10
#define TT_DOMAIN_TECHNICAL 11
#define TT_DOMAIN_CONSTRUCTION 12
#define TT_DOMAIN_RAIL    13
#define TT_DOMAIN_COUNT   14
// Tooltip keys. The station's keys ARE its stored series names (unchanged); the
// warehouse and factory panels use these fixed keys because their elements are not
// all per-resource series. The copy tables keyed by them live with the engine.
#define TT_STORAGE_TITLE        "storage.title"
#define TT_STORAGE_LANE         "storage.lane"
#define TT_FACTORY_OUTPUT       "factory.output"
#define TT_FACTORY_DETAILED     "factory.detailed"
#define TT_FACTORY_THROUGHPUT   "factory.throughput"
#define TT_FACTORY_OUTPUT_ROW   "factory.outputrow"
#define TT_FACTORY_INPUT_ROW    "factory.inputrow"
#define TT_FACTORY_WORKERS      "factory.workers"
#define TT_FACTORY_PRODUCTIVITY "factory.productivity"
#define TT_FACTORY_POWER        "factory.power"
#define TT_FACTORY_STOCK_OUT    "factory.stockout"
#define TT_FACTORY_STOCK_IN     "factory.stockin"
#define TT_FACTORY_LIMIT        "factory.limit"
#define TT_STORAGE_SUMMARY      "storage.summary"
#define TT_MINE_EXTRACTION      "mine.extraction"
#define TT_MINE_TOTAL           "mine.total"
#define TT_HEAT_GENERATED       "heat.generated"
#define TT_HEAT_FUEL_CONSUMED   "heat.fuel_consumed"
#define TT_HEAT_FUEL_STOCK      "heat.fuel_stock"
#define TT_HEAT_WORKERS_PRESENT "heat.workers_present"
#define TT_HEAT_PRODUCTION_FACTOR "heat.production_factor"
#define TT_HEAT_RUNWAY          "heat.runway"
#define TT_WATER_PROCESSED      "water.processed"
#define TT_WATER_WORKERS        "water.workers"
#define TT_WATER_FACTOR         "water.factor"
#define TT_POWER_ELECTRICITY    "power.electricity"
#define TT_POWER_FUEL           "power.fuel"
#define TT_POWER_STOCK          "power.stock"
#define TT_POWER_STAFF          "power.staff"
#define TT_POWER_FACTOR         "power.factor"
#define TT_SERVICE_STAFF        "service.staff"
#define TT_SERVICE_SPECIALISTS  "service.specialists"
#define TT_SERVICE_SERVED       "service.served"
#define TT_SERVICE_WAITING      "service.waiting"
#define TT_SERVICE_GOODS        "service.goods"
#define TT_FARM_STORE           "farm.store"
#define TT_FARM_FIELDS          "farm.fields"
#define TT_FARM_MACHINES        "farm.machines"
#define TT_FARM_WORKERS         "farm.workers"
#define TT_FARM_GROWTH          "farm.growth"
#define TT_OFFICE_OUT           "distribution.out"
#define TT_OFFICE_LADEN         "distribution.laden"
#define TT_OFFICE_LOAD          "distribution.load"
#define TT_OFFICE_PARKED        "distribution.parked"
#define TT_OFFICE_GONE          "distribution.gone"
#define TT_OFFICE_ANY_GONE      "distribution.any_gone"
#define TT_TRASH_GENERATED      "trash.generated"
#define TT_TRASH_COLLECTED      "trash.collected"
#define TT_TRASH_STORED         "trash.stored"
#define TT_TRASH_FULL           "trash.full"
#define TT_TRASH_SOME_FULL      "trash.some_full"
#define TT_TECHNICAL_OUT        "technical.out"
#define TT_TECHNICAL_LADEN      "technical.laden"
#define TT_TECHNICAL_PARKED     "technical.parked"
#define TT_OFFICE_FULL          "distribution.full"
#define TT_OFFICE_PART          "distribution.part"
#define TT_CONSTRUCTION_OUT     "construction.out"
#define TT_CONSTRUCTION_LADEN   "construction.laden"
#define TT_CONSTRUCTION_LOAD    "construction.load"
#define TT_CONSTRUCTION_FULL    "construction.full"
#define TT_CONSTRUCTION_PART    "construction.part"
#define TT_CONSTRUCTION_BUSES   "construction.buses"
#define TT_CONSTRUCTION_MECHANISMS "construction.mechanisms"
#define TT_RAIL_OUT             "rail.out"
#define TT_RAIL_LADEN           "rail.laden"
#define TT_RAIL_LOAD            "rail.load"
#define TT_RAIL_FULL            "rail.full"
#define TT_RAIL_PART            "rail.part"
#define TT_RAIL_PARKED          "rail.parked"
#define TT_JOBS                 "job.routes"
// Per-frame reset + cursor read. Returns the pixels the cursor was pushed by to
// reach the panel's unscrolled content space (the caller needs it again for the
// visible-band clamp). `enabled` is the panel's own feature flag.
static float TooltipBeginFrame(unsigned char* window, int domain, bool enabled,
                               int* panelOkOut);
// One hoverable element. `name` is the friendly resource name for copy that is
// templated per resource (NULL for fixed copy). Cheap no-op when the domain is off.
static void TooltipHitTest(int domain, const char* key, const wchar_t* name,
                           float left, float top, float right, float bottom);
// The days this panel's points stand for: `bucketWidth` each, cut off at the first and last
// day there is. Once per frame, before the first TooltipHitPoint.
static void TooltipSetRange(long long bucketWidth, long long first, long long last);
struct RenderDay;
// The point of a graph under the cursor: its date, value and how much of it was recorded. Call
// right after the TooltipHitTest of the lane it belongs to, with the graph's own rectangle.
// Returns the index of that point, or -1.
// FINE_DECIMALS: as many as the value needs.
#define FINE_DECIMALS (-1)
// Sparklines have no numeric axis. Keep significant digits even for very small flows.
#define SPARK_PRECISION (-2)
static int TooltipHitPoint(const RenderDay* points, int count, float x, float y, float width,
                           float height, float dpi, const wchar_t* unit, int decimals);
// One more sentence for the same box, if this lane is the one hovered.
static void TooltipNote(const char* key, const wchar_t* text);
// And a list above the description, its lines divided by '\n'.
static void TooltipList(const char* key, const wchar_t* text);
// Draws the hovered element's box LAST, clamped inside the panel's visible band.
static void TooltipEndFrame(unsigned char* window, float dpi, void* font,
                            float contentBottom, float scrollPixels);
// Throttled diagnostic (one line per second per domain). The only observable a
// tooltip that never appears has. `window` is only read for the measure-pass
// fields, so a panel that never opens and a panel that opens but never composites
// are distinguishable from the log alone.
static void TooltipProbe(const char* tag, unsigned char* window, int domain,
                         int id, bool enabled);

static const C3DColor kSeriesColors[6] = {
    { 0.56f, 0.055f, 0.10f, 1.0f },
    { 0.045f, 0.40f, 0.39f, 1.0f },
    { 0.70f, 0.25f, 0.035f, 1.0f },
    { 0.055f, 0.31f, 0.58f, 1.0f },
    { 0.43f, 0.16f, 0.57f, 1.0f },
    { 0.36f, 0.43f, 0.045f, 1.0f },
};
static C3DColor SeriesColor(const StatsRenderFactoryRef* factory, int series)
{
    int workers = factory->outputCount + factory->inputCount;
    if (series == workers) return { 0.12f, 0.11f, 0.10f, 1.0f };
    if (series == workers + 1) return { 0.82f, 0.45f, 0.015f, 1.0f };

    int paletteIndex = series < factory->outputCount
        ? series % 6 : (series - factory->outputCount + 1) % 6;
    C3DColor color = kSeriesColors[paletteIndex];
    float lift = 0.12f * (float)(series / 6);
    color.r += (0.82f - color.r) * lift;
    color.g += (0.72f - color.g) * lift;
    color.b += (0.58f - color.b) * lift;
    return color;
}

static unsigned long SeriesTextColor(const StatsRenderFactoryRef* factory, int series)
{
    C3DColor color = SeriesColor(factory, series);
    unsigned r = (unsigned)(color.r * 255.0f);
    unsigned g = (unsigned)(color.g * 255.0f);
    unsigned b = (unsigned)(color.b * 255.0f);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static const wchar_t* DailyFlowUnit(int unitKind)
{
    if (unitKind == STATS_UNIT_MASS) return L"t/day";
    if (unitKind == STATS_UNIT_VOLUME) return L"m3/day";
    if (unitKind == STATS_UNIT_ELECTRIC) return L"MWh/day";
    if (unitKind == STATS_UNIT_HEAT) return L"GJ/day";
    if (unitKind == STATS_UNIT_COUNT) return L"units/day";
    return L"units/day";
}

static const wchar_t* StockUnit(int unitKind)
{
    if (unitKind == STATS_UNIT_MASS) return L"t";
    if (unitKind == STATS_UNIT_VOLUME) return L"m3";
    if (unitKind == STATS_UNIT_ELECTRIC) return L"MWh";
    if (unitKind == STATS_UNIT_HEAT) return L"GJ";
    if (unitKind == STATS_UNIT_COUNT) return L"units";
    return L"units";
}

static void FriendlyResourceName(const char* source, wchar_t* out, size_t capacity)
{
    if (!capacity) return;
    out[0] = 0;
    if (!source) return;
    if (_stricmp(source, "eletric") == 0)
    {
        wcscpy_s(out, capacity, L"Electricity");
        return;
    }
    if (_stricmp(source, "usagewater") == 0)
    {
        wcscpy_s(out, capacity, L"Sewage");
        return;
    }
    if (_stricmp(source, "plants") == 0)
    {
        wcscpy_s(out, capacity, L"Grain");
        return;
    }
    // Display-only relabel of the station flow "arrivals" series: the stored key
    // (STATION_FLOW_NAME_ARRIVALS) stays "arrivals" so existing archives parse
    // unchanged; only the rendered lane label reads "Arriving to wait" to make
    // clear this counts queue-rise (people arriving to WAIT), not vehicle drop-offs.
    if (_stricmp(source, "arrivals") == 0)
    {
        wcscpy_s(out, capacity, L"Arriving to wait");
        return;
    }
    // "Net" is honest about the per-tick net limitation of the vehicle-side
    // served/alightings deltas (GLM rec 3): a tick that both unloads and loads
    // is captured as its net change. Stored keys stay "served"/"alightings".
    if (_stricmp(source, "served") == 0)
    {
        wcscpy_s(out, capacity, L"Net served");
        return;
    }
    if (_stricmp(source, "alightings") == 0)
    {
        wcscpy_s(out, capacity, L"Net alightings");
        return;
    }
    // Commute-weighted alightings ("Adjusted workers/day"): each delivered worker
    // scaled by their travel-derived labor multiplier. Stored key stays "adjusted".
    if (_stricmp(source, "adjusted") == 0)
    {
        wcscpy_s(out, capacity, L"Adjusted workers");
        return;
    }
    // Mean commute time (wait+ride) of the day's delivered workers. Stored raw
    // (+0x70 units); both the summary line and this lane render it in HOURS via
    // StationTravelHours(), and the lane label carries no "/ day" suffix.
    if (_stricmp(source, "travel") == 0)
    {
        wcscpy_s(out, capacity, L"Avg travel");
        return;
    }
    // Avg bus fill (load factor: onboard / seat capacity) of the buses that served
    // this stop, stored as a PERCENT (0..100). Stored key stays "fill".
    if (_stricmp(source, "fill") == 0)
    {
        wcscpy_s(out, capacity, L"Bus fill");
        return;
    }
    // People who were aboard when a bus reached this stop and did not get off here,
    // summed over the day's visits. Stored key stays "carried".
    if (_stricmp(source, "carried") == 0)
    {
        wcscpy_s(out, capacity, L"Carried past");
        return;
    }

    bool capitalize = true;
    size_t written = 0;
    for (size_t i = 0; source[i] && written + 1 < capacity; i++)
    {
        unsigned char c = (unsigned char)source[i];
        if (c == '_')
        {
            out[written++] = L' ';
            capitalize = true;
            continue;
        }
        if (capitalize && c >= 'a' && c <= 'z') c -= 'a' - 'A';
        out[written++] = (wchar_t)c;
        capitalize = false;
    }
    out[written] = 0;
}

struct alignas(8) GraphSegmentCommand
{
    bool drawEndpoints;
    unsigned char reserved0[7];
    double x0;
    double y0;
    double x1;
    double y1;
    C3DColor color;
    float thickness;
    unsigned char reserved1[4];
};

static_assert(sizeof(bool) == 1, "graph command bool must be one byte");
static_assert(sizeof(GraphSegmentCommand) == 0x40, "graph command size changed");
static_assert(offsetof(GraphSegmentCommand, drawEndpoints) == 0x00, "graph flags moved");
static_assert(offsetof(GraphSegmentCommand, x0) == 0x08, "graph x0 moved");
static_assert(offsetof(GraphSegmentCommand, y0) == 0x10, "graph y0 moved");
static_assert(offsetof(GraphSegmentCommand, x1) == 0x18, "graph x1 moved");
static_assert(offsetof(GraphSegmentCommand, y1) == 0x20, "graph y1 moved");
static_assert(offsetof(GraphSegmentCommand, color) == 0x28, "graph color moved");
static_assert(offsetof(GraphSegmentCommand, thickness) == 0x38, "graph thickness moved");

typedef void (*t_DrawGraphSegment)(void*, const GraphSegmentCommand*);
typedef bool (*t_DrawExpandControl)(void*, void*, float, float, bool, float);

struct RenderFactorySnapshot
{
    volatile LONG sequence;
    int count;
    StatsRenderFactoryRef factories[STATS_RENDER_FACTORY_CAPACITY];
    StatsIndex<STATS_RENDER_FACTORY_CAPACITY> byBuilding;
};

struct RenderDay
{
    int year;
    int day;
    int present;
    int observedDays; // recorded days behind the value; 0 is a gap the lane drew over
    unsigned long long epochHash;
    double quantity;
};

struct RenderSeries
{
    volatile LONG sequence;
    int used;
    long long recency;
    long long loadState;
    int logicalId;
    int generation;
    int resource;
    int start;
    int count;
    RenderDay days[RENDER_HISTORY_DAYS];
};

struct FullRenderHistory
{
    volatile LONG sequence;
    int used;
    long long recency;
    long long loadState;
    int logicalId;
    int generation;
    int count;
    long requestId;
    long long durableStartOrdinal;
    long long durableEndOrdinal;
    HistoryBinningPlan plan; // the response on screen, not the next selection still in flight
    StatsRenderDailyFrame days[STATS_RENDER_FULL_DAYS];
};

struct ExpectedHistoryResponse
{
    int used;
    long long loadState;
    int logicalId;
    int generation;
    long requestId;
};

// The date preset a newly-allocated panel state starts on: 6, the TRAILING
// twelve months. Named rather than written as a literal at the assignment,
// because DateRangeFilterSelfTest pins THIS constant - so moving the default
// back to "All" (or anywhere else that is not a trailing year) turns that
// self-test red instead of leaving a green proof about a preset no panel is
// ever actually given.
#define CHART_DEFAULT_DATE_PRESET 6

struct ChartInteractionState
{
    int used;
    int domain;
    long long loadState;
    int logicalId;
    int generation;
    long long recency;
    int expanded;
    int defaultsApplied; // one-time default for `expanded` per collapsible section
    unsigned long long selectionMask;
    int seriesPage;
    int datePreset;
    long long customStartOrdinal;
    long long customEndOrdinal;
    long requestId;
    long long requestedStartOrdinal;
    long long requestedEndOrdinal;
    long liveRevision;
};

static const TsmHost* g_host;
static unsigned char* g_exeBase;
// Travel-time unit conversion for the "Avg travel" display (set from stats.ini
// [servedflow]). +0x70 units per game-hour, and the despawn horizon in hours.
static float g_p70UnitsPerHour = 114.0f;
static float g_despawnHours = 5.0f;

// THE single conversion for avg-travel display. Both readers of the 'travel'
// series - the "Avg travel to stop: ~2.2h" summary row and the 'travel' LANE -
// call this, so the two views can never disagree about the same day.
//
// STORAGE DECISION (deliberate): the collected/archived series stays in RAW
// Person+0x70 units - CloseBucket() must NOT convert. p70_units_per_hour
// (default 114.0, derived from the ~570 == 5h despawn anchor) is an ESTIMATE;
// baking it into the archive would freeze every historical day at today's guess
// and make old data uncorrectable if the constant is later refined. Converting
// HERE, at render, keeps the record lossless and the estimate retunable while
// still showing the chart in hours.
//
// Fallback: a zero / negative / non-finite constant never divides - the raw
// value is returned unchanged, so the lane and the summary degrade together to
// raw units instead of producing inf/NaN.
static double StationTravelHours(double rawP70)
{
    if (!_finite(rawP70) || rawP70 < 0.0) return 0.0;
    if (!_finite(g_p70UnitsPerHour) || g_p70UnitsPerHour <= 0.0f) return rawP70;
    double hours = rawP70 / (double)g_p70UnitsPerHour;
    if (!_finite(hours) || hours < 0.0) return 0.0;
    return hours;
}
// Hover-tooltip state. g_getMouseSolid/g_mouseObject are the native cursor source;
// g_tooltipEnabled is 0 until resolved, 1 when armed, -1 after a fault (permanent).
typedef void* (*t_GetMouseSolid)(void* input, void* resultVector3);
static t_GetMouseSolid g_getMouseSolid;
static void* g_mouseObject;
static volatile LONG g_tooltipEnabled;
// Per-frame cursor + the lane hovered this frame (drawn last so it sits on top).
static bool g_frameCursorValid;
static float g_frameCursorX, g_frameCursorY;
static bool g_ttHave;
static char g_ttKey[STORAGE_RESOURCE_NAME_CAPACITY];
// Which panel is drawing this frame, whether its tooltip flag is on, and the
// friendly resource name for copy that is templated per resource.
static int  g_ttDomain = TT_DOMAIN_STATION;
static bool g_ttFrameEnabled;
static wchar_t g_ttName[64];
static wchar_t g_ttPoint[256]; // the hovered point, and
static wchar_t g_ttNote[320];  // the lane's own figure, both above the description
static wchar_t g_ttList[4096]; // instead of that a list, each line of it from a line of its own
static long long g_ttBucketWidth, g_ttRangeFirst, g_ttRangeLast;
// Hover probe (throttled to one line per second, tooltip feature flag only). It
// exists because a tooltip that never appears has no other observable: it reports
// the RAW cursor, the cursor after the content-space transform, the scroll value
// that transform used, whether the authoritative panel field was readable, and the
// FIRST lane rect the hit-test compared against. A drift between raw/adj, or a
// lane0 rect nowhere near the cursor, names the failure without guessing.
static float g_probeRawX, g_probeRawY;      // cursor exactly as GetMouseSolid gave it
static float g_probeScroll;                 // pixels added to push it into content space
static int   g_probePanelOk;                // 1 = panel+0x674C read, 0 = window+0x604 fallback
static int   g_probeLaneCount;              // lanes hit-tested this frame
static bool  g_probeLaneHave;               // lane0 rect recorded
static float g_probeLaneRect[4];            // l, t, r, b of the first lane tested
static char  g_probeLaneKey[STORAGE_RESOURCE_NAME_CAPACITY];
static ULONGLONG g_probeLastTick[TT_DOMAIN_COUNT];
// One-shot per domain: the geometry the tooltip box was clamped with. This is the
// evidence that closed the window+0x250 trap (STATION_WINDOW_GEOMETRY_RE.md G1/G2).
static volatile LONG g_clampLogged[TT_DOMAIN_COUNT];
// Tooltip gate 1 - top layer. 1 = the barrier imports resolved and may be run,
// 0 = disarmed (tooltip draws exactly as it did before this change).
static volatile LONG g_tooltipTopLayer;
static t_PanelEndDraw g_panelEndDraw;
static t_PrintAllTexts g_printAllTexts;
static t_PanelBeginDraw g_panelBeginDraw;
static t_PanelSetClipping g_panelSetClipping; // the dashboard's; a panel stays in its window's
static const char* g_basicTechnique;
// Barrier accounting is PER DOMAIN, and that is the whole point of it.
// The "warehouse window will not open with storage_tooltips = 1" report named this
// barrier as the suspect, and the log could not confirm or deny it: these three
// flags used to be process-wide one-shots, so whichever panel composited first
// (always the station one) claimed the line and the storage path stayed invisible.
// Per domain, one run with the flag on answers "did the barrier ever run on the
// storage path, and if not, which gate refused it" without any guessing.
static LONG g_barrierRanLogged[TT_DOMAIN_COUNT];
static LONG g_barrierMeasureLogged[TT_DOMAIN_COUNT];
static LONG g_barrierUnreadableLogged[TT_DOMAIN_COUNT];
// Counters behind the same question, reported by TooltipProbe:
//   boxes   - DrawTooltipBox was entered (a lane was hovered and had copy)
//   ran     - the compositing barrier actually executed
//   skipped - the barrier refused (measure pass, unreadable fields, or disarmed)
static volatile LONG g_ttBoxes[TT_DOMAIN_COUNT];
static volatile LONG g_ttBarrierRan[TT_DOMAIN_COUNT];
static volatile LONG g_ttBarrierSkipped[TT_DOMAIN_COUNT];
// Tooltip gate 2 - exact text measurement. The panel font pointer is null until
// the game creates it, so this latches lazily on the first tooltip draw:
// 0 = unresolved, 1 = armed, -1 = permanently fell back to the width estimate.
static volatile LONG g_tooltipMeasure;
static void* g_calcRectExpected;              // exported CalcRectLeftUnicodeNoArg
static t_CalcRectLeftUnicodeNoArg g_calcRectNoArg;
// Tooltip gate 3 - non-varargs text. Falls back to the existing L"%ls" call.
static t_PrintLeftUnicodeNoArg g_printLeftNoArg;
static t_FactoryPanel g_originalFactoryPanel;
static t_PrintLeftUnicode g_printLeftUnicode;
static t_DrawGraphSegment g_drawGraphSegment;
// Off by default. A deliberate run limits each polyline to N candidate segments
// and can substitute flat/zigzag geometry to separate count from slope effects.
static int g_graphLadderSegments;
static int g_graphLadderShape; // 0 real, 1 flat, 2 zigzag
static volatile LONG g_graphLadderLogCount;
static t_DrawExpandControl g_drawExpandControl;
static volatile LONG g_renderEnabled;
static volatile LONG g_graphEnabled;
static volatile LONG g_graphUnavailableLogged;
static volatile LONG g_interactionEnabled;
static volatile LONG g_renderThreadId;
static volatile LONG g_renderThreadRejectLogged;
static volatile LONG g_anchorLogged;
static volatile LONG g_interactionLogged;
static long long g_interactionRecency;
static ChartInteractionState g_chartInteraction[RENDER_FACTORY_CAPACITY];
static RenderFactorySnapshot g_factorySnapshots[2];
static volatile LONG g_publishedFactorySnapshot = -1;
static LONG g_factorySnapshotWrite;
static RenderSeries g_series[RENDER_SERIES_CAPACITY];
static FullRenderHistory g_fullHistory[RENDER_FACTORY_CAPACITY];
static volatile LONG64 g_historyLoadState;
static long long g_historyPublishSequence;
#define RENDER_HISTORY_REQUEST_CAPACITY 16
static StatsRenderHistoryRequest g_historyRequests[RENDER_HISTORY_REQUEST_CAPACITY];
static volatile LONG64 g_historyRequestHead;
static volatile LONG64 g_historyRequestTail;
static volatile LONG g_historyRequestId;
static volatile LONG g_historyRequestGate;
static ExpectedHistoryResponse g_expectedHistoryResponses[RENDER_FACTORY_CAPACITY];
static volatile LONG g_liveHistoryRevision;
// The panel hook is single-render-thread owned. Keep large scratch off that thread's stack.
static StatsRenderFactoryRef g_factoryScratch;
static RenderDay g_compactDayScratch[RENDER_HISTORY_DAYS];
static StatsRenderDailyFrame g_fullFrameScratch[STATS_RENDER_FULL_DAYS];
static HistoryBinningPlan g_fullFramePlanScratch;
static RenderDay g_throughputScratch[6][STATS_RENDER_FULL_DAYS];
static RenderDay g_operationsScratch[2][STATS_RENDER_FULL_DAYS];
static RenderDay g_stockValueScratch[STATS_RENDER_FULL_DAYS];
static RenderDay g_stockWarningScratch[STATS_RENDER_FULL_DAYS];
static RenderDay g_expandedChartScratch[6][STATS_RENDER_FULL_DAYS];
// Sized for the LARGER of the warehouse's two histories - the 64-day daily tail
// and the 96-frame full-span ring - because one panel draw uses one or the
// other, never both, and a buffer sized for the tail would overrun the moment a
// selection reached past it.
#define STORAGE_DRAW_FRAMES \
    (STORAGE_RENDER_DAYS > STORAGE_RENDER_SPAN_FRAMES \
        ? STORAGE_RENDER_DAYS : STORAGE_RENDER_SPAN_FRAMES)
static StatsRenderDailyFrame g_storageDateFrameScratch[STORAGE_DRAW_FRAMES];
static RenderDay g_storageSeriesScratch[2][STORAGE_DRAW_FRAMES];
static int g_storageResourceOrder[STORAGE_MAX_TOTAL_ENTRIES];
// Warehouse lane culling is armed only once StorageCullSelfTest has passed at
// install, and stays off if it has not run at all. The honest degradation for a
// display filter nothing has proved is the behaviour it replaced - draw every
// lane - never "hide lanes on the strength of arithmetic we did not check".
static volatile LONG g_storageCullProven;
static volatile LONG g_storageRejectMask;
// Dedicated scratch for the station waiting-history variant so the storage draw
// path stays byte-identical. Single render thread draws one panel at a time.
// Sized like the storage scratch above, and for the same reason: the station
// panel draws either the 64-day daily tail or the 96-frame span ring.
static StatsRenderDailyFrame g_stationDateFrameScratch[STORAGE_DRAW_FRAMES];
static RenderDay g_stationSeriesScratch[STORAGE_DRAW_FRAMES];
static volatile LONG g_stationRejectMask;
// Same discipline for the mine extraction lane: its own scratch, so neither the
// storage nor the station draw path changes a byte.
// Sized for the larger of the mine's two histories: the 64-day daily tail and
// the 96-frame full-span ring.
#define MINE_DRAW_FRAMES \
    (MINE_HISTORY_RENDER_DAYS > MINE_HISTORY_SPAN_FRAMES \
        ? MINE_HISTORY_RENDER_DAYS : MINE_HISTORY_SPAN_FRAMES)
static StatsRenderDailyFrame g_mineDateFrameScratch[MINE_DRAW_FRAMES];
static RenderDay g_mineSeriesScratch[MINE_DRAW_FRAMES];
#if STATS_FEAT_HEAT_HISTORY
static HeatRenderBuilding g_heatBuildingScratch;
static volatile LONG g_heatRenderEnabled = 1;
#endif
static volatile LONG g_mineRejectMask;

static bool RejectStorageChart(LONG bit, const char* reason)
{
    if ((InterlockedOr(&g_storageRejectMask, bit) & bit) == 0 && g_host && g_host->log)
        g_host->log("stats STORAGE_SHARED reject=%s", reason);
    return false;
}

static bool RejectStationChart(LONG bit, const char* reason)
{
    if ((InterlockedOr(&g_stationRejectMask, bit) & bit) == 0 && g_host && g_host->log)
        g_host->log("stats STATION_SHARED reject=%s", reason);
    return false;
}

static bool RejectMineChart(LONG bit, const char* reason)
{
    if ((InterlockedOr(&g_mineRejectMask, bit) & bit) == 0 && g_host && g_host->log)
        g_host->log("stats MINE_SHARED reject=%s", reason);
    return false;
}

static bool IsSeriesActive(const RenderSeries* series);

void StatsRenderPublishFactories(const StatsRenderFactoryRef* factories, int count)
{
    if (count < 0) count = 0;
    if (count > STATS_RENDER_FACTORY_CAPACITY) count = STATS_RENDER_FACTORY_CAPACITY;

    LONG index = g_factorySnapshotWrite++ & 1;
    RenderFactorySnapshot* slot = &g_factorySnapshots[index];
    InterlockedIncrement(&slot->sequence);
    slot->count = count;
    // A typical factory has one output and a few inputs. Copy only the
    // populated prefix of each array, never all 32 descriptor slots.
    for (int i = 0; i < count; ++i)
    {
        const StatsRenderFactoryRef& src = factories[i];
        StatsRenderFactoryRef& dst = slot->factories[i];
        if ((unsigned)src.outputCount > STATS_RENDER_METRIC_CAPACITY ||
            (unsigned)src.inputCount > STATS_RENDER_METRIC_CAPACITY) { dst = src; continue; }
        memcpy(&dst, &src, offsetof(StatsRenderFactoryRef, outputs) + src.outputCount * sizeof(src.outputs[0]));
        memcpy(dst.inputs, src.inputs, src.inputCount * sizeof(src.inputs[0]));
        dst.liveWater = src.liveWater;
    }
    slot->byBuilding.clear();
    // The earliest entry wins, just as in the former forward scan.
    for (int i = count - 1; i >= 0; --i) slot->byBuilding.put(factories[i].building, i);
    MemoryBarrier();
    InterlockedIncrement(&slot->sequence);
    InterlockedExchange(&g_publishedFactorySnapshot, index);
}

void StatsRenderResetHistory(long long loadState)
{
    if (loadState == InterlockedCompareExchange64(&g_historyLoadState, 0, 0)) return;
    while (InterlockedCompareExchange(&g_historyRequestGate, 1, 0) != 0)
        Sleep(0);
    // The game can replace its UI/render thread after returning to the main menu.
    // Reclaim only at this verified load-state seam; foreign threads remain rejected
    // throughout an active save.
    InterlockedExchange(&g_renderThreadId, 0);
    for (int i = 0; i < RENDER_SERIES_CAPACITY; i++)
    {
        RenderSeries* series = &g_series[i];
        InterlockedIncrement(&series->sequence);
        series->used = 0;
        series->start = 0;
        series->count = 0;
        MemoryBarrier();
        InterlockedIncrement(&series->sequence);
    }
    for (int i = 0; i < RENDER_FACTORY_CAPACITY; i++)
    {
        FullRenderHistory* history = &g_fullHistory[i];
        InterlockedIncrement(&history->sequence);
        history->used = 0;
        history->count = 0;
        MemoryBarrier();
        InterlockedIncrement(&history->sequence);
    }
    InterlockedExchange64(&g_historyLoadState, loadState);
    g_historyPublishSequence = 0;
    memset(g_expectedHistoryResponses, 0, sizeof(g_expectedHistoryResponses));
    InterlockedExchange(&g_liveHistoryRevision, 0);
    InterlockedExchange(&g_historyRequestGate, 0);
}

static RenderSeries* BeginSeriesWrite(int logicalId, int generation, int resource)
{
    RenderSeries* freeSeries = NULL;
    RenderSeries* series = NULL;
    RenderSeries* oldest = NULL;
    for (int i = 0; i < RENDER_SERIES_CAPACITY; i++)
    {
        RenderSeries* candidate = &g_series[i];
        if (!candidate->used)
        {
            if (!freeSeries) freeSeries = candidate;
            continue;
        }
        if (!IsSeriesActive(candidate) &&
            (!oldest || candidate->recency < oldest->recency))
            oldest = candidate;
        if (candidate->loadState == g_historyLoadState &&
            candidate->logicalId == logicalId && candidate->resource == resource)
        {
            series = candidate;
            break;
        }
    }
    if (!series) series = freeSeries;
    if (!series) series = oldest;
    if (!series) return NULL;

    InterlockedIncrement(&series->sequence);
    if (!series->used || series->loadState != g_historyLoadState ||
        series->generation != generation)
    {
        series->used = 1;
        series->loadState = g_historyLoadState;
        series->logicalId = logicalId;
        series->generation = generation;
        series->resource = resource;
        series->start = 0;
        series->count = 0;
    }
    series->recency = ++g_historyPublishSequence;
    return series;
}

static void EndSeriesWrite(RenderSeries* series)
{
    MemoryBarrier();
    InterlockedIncrement(&series->sequence);
}

void StatsRenderPublishDay(int logicalId, int generation, int resource,
                           int year, int day, double quantity)
{
    if (!g_historyLoadState || logicalId <= 0 || generation < 0 || resource < 0 ||
        year < 0 || day < 0 || day >= 365 || !_finite(quantity) || quantity < 0.0)
        return;

    RenderSeries* series = BeginSeriesWrite(logicalId, generation, resource);
    if (!series) return;

    if (series->count)
    {
        int last = (series->start + series->count - 1) % RENDER_HISTORY_DAYS;
        if (series->days[last].year == year && series->days[last].day == day)
        {
            series->days[last].quantity = quantity;
            series->days[last].present = 1;
            series->days[last].epochHash = 0;
            EndSeriesWrite(series);
            return;
        }
    }

    int write;
    if (series->count < RENDER_HISTORY_DAYS)
    {
        write = (series->start + series->count) % RENDER_HISTORY_DAYS;
        series->count++;
    }
    else
    {
        write = series->start;
        series->start = (series->start + 1) % RENDER_HISTORY_DAYS;
    }
    series->days[write].year = year;
    series->days[write].day = day;
    series->days[write].present = 1;
    series->days[write].epochHash = 0;
    series->days[write].quantity = quantity;
    EndSeriesWrite(series);
}

void StatsRenderSeedDay(int logicalId, int generation, int resource,
                        int year, int day, double quantity)
{
    if (!g_historyLoadState || logicalId <= 0 || generation < 0 || resource < 0 ||
        year < 0 || day < 0 || day >= 365 || !_finite(quantity) || quantity < 0.0)
        return;

    RenderSeries* series = BeginSeriesWrite(logicalId, generation, resource);
    if (!series) return;

    RenderDay ordered[RENDER_HISTORY_DAYS + 1];
    int count = series->count;
    for (int i = 0; i < count; i++)
    {
        ordered[i] = series->days[(series->start + i) % RENDER_HISTORY_DAYS];
        if (ordered[i].year == year && ordered[i].day == day)
        {
            EndSeriesWrite(series); // Live data already owns this date.
            return;
        }
    }
    ordered[count].year = year;
    ordered[count].day = day;
    ordered[count].present = 1;
    ordered[count].epochHash = 0;
    ordered[count].quantity = quantity;
    count++;

    for (int i = 1; i < count; i++)
    {
        RenderDay value = ordered[i];
        int j = i;
        while (j > 0 && (ordered[j - 1].year > value.year ||
               (ordered[j - 1].year == value.year && ordered[j - 1].day > value.day)))
        {
            ordered[j] = ordered[j - 1];
            j--;
        }
        ordered[j] = value;
    }

    int first = count > RENDER_HISTORY_DAYS ? count - RENDER_HISTORY_DAYS : 0;
    series->start = 0;
    series->count = count - first;
    for (int i = 0; i < series->count; i++) series->days[i] = ordered[first + i];
    EndSeriesWrite(series);
}

static bool ValidFullFrame(const StatsRenderFactoryRef* factory,
                           const StatsRenderDailyFrame* frame)
{
    if (!factory || !frame || factory->logicalId <= 0 || factory->generation < 0 ||
        factory->outputCount < 0 || factory->outputCount > STATS_RENDER_METRIC_CAPACITY ||
        factory->inputCount < 0 || factory->inputCount > STATS_RENDER_METRIC_CAPACITY ||
        frame->year < 0 || frame->day < 0 || frame->day >= 365 ||
        frame->outputCount < 0 || frame->outputCount > STATS_RENDER_METRIC_CAPACITY ||
        frame->inputCount < 0 || frame->inputCount > STATS_RENDER_METRIC_CAPACITY ||
        frame->acceptedOutputCount < 0 ||
        frame->acceptedOutputCount > STATS_RENDER_METRIC_CAPACITY ||
        frame->acceptedInputCount < 0 ||
        frame->acceptedInputCount > STATS_RENDER_METRIC_CAPACITY ||
        frame->stockInputCount < 0 ||
        frame->stockInputCount > STATS_RENDER_METRIC_CAPACITY ||
        frame->stockOutputCount < 0 ||
        frame->stockOutputCount > STATS_RENDER_METRIC_CAPACITY ||
        !_finite(frame->workers) || frame->workers < 0.0f ||
        !_finite(frame->workersNeeded) || frame->workersNeeded < 0.0f ||
        frame->waterDays < 0 || frame->qualityDays < 0 || frame->qualityDays > frame->waterDays ||
        (frame->waterDays && (!_finite(frame->waterLowFlowPercent) ||
            frame->waterLowFlowPercent < 0 || frame->waterLowFlowPercent > 100)) ||
        (frame->qualityDays && (!_finite(frame->waterQualityPercent) ||
            frame->waterQualityPercent < 0 || frame->waterQualityPercent > 100)) ||
        !_finite(frame->factor) || frame->factor < 0.0f ||
        !_finite(frame->powerAvailability) || frame->powerAvailability < -1.0f ||
        frame->powerAvailability > 100.0f ||
        !_finite(frame->auxiliaryElectricity) || frame->auxiliaryElectricity < -1.0f)
        return false;
    for (int i = 0; i < frame->outputCount; i++)
        if (frame->outputs[i].descriptorSlot >= factory->outputCount ||
            !_finite(frame->outputs[i].quantity) ||
            frame->outputs[i].quantity < 0.0f)
            return false;
    for (int i = 0; i < frame->inputCount; i++)
        if (frame->inputs[i].descriptorSlot >= factory->inputCount ||
            !_finite(frame->inputs[i].quantity) ||
            frame->inputs[i].quantity < 0.0f)
            return false;
    for (int i = 0; i < frame->acceptedOutputCount; i++)
        if (frame->acceptedOutputs[i].descriptorSlot >= factory->outputCount ||
            !_finite(frame->acceptedOutputs[i].quantity) ||
            frame->acceptedOutputs[i].quantity < 0.0f)
            return false;
    for (int i = 0; i < frame->acceptedInputCount; i++)
        if (frame->acceptedInputs[i].descriptorSlot >= factory->inputCount ||
            !_finite(frame->acceptedInputs[i].quantity) ||
            frame->acceptedInputs[i].quantity < 0.0f)
            return false;
    for (int i = 0; i < frame->stockInputCount; i++)
        if (frame->stockInputs[i].descriptorSlot >= factory->inputCount ||
            !_finite(frame->stockInputs[i].quantity) ||
            frame->stockInputs[i].quantity < 0.0f)
            return false;
    for (int i = 0; i < frame->stockOutputCount; i++)
        if (frame->stockOutputs[i].descriptorSlot >= factory->outputCount ||
            !_finite(frame->stockOutputs[i].quantity) ||
            frame->stockOutputs[i].quantity < 0.0f ||
            !_finite(frame->stockOutputs[i].capacity) ||
            frame->stockOutputs[i].capacity < 0.0f)
            return false;
    return true;
}

static FullRenderHistory* BeginFullHistoryWrite(const StatsRenderFactoryRef* factory)
{
    FullRenderHistory* freeHistory = NULL;
    FullRenderHistory* oldest = NULL;
    for (int i = 0; i < RENDER_FACTORY_CAPACITY; i++)
    {
        FullRenderHistory* candidate = &g_fullHistory[i];
        if (!candidate->used)
        {
            if (!freeHistory) freeHistory = candidate;
            continue;
        }
        if (candidate->loadState == g_historyLoadState &&
            candidate->logicalId == factory->logicalId &&
            candidate->generation == factory->generation)
        {
            InterlockedIncrement(&candidate->sequence);
            candidate->recency = ++g_historyPublishSequence;
            return candidate;
        }
        // With more factories than slots every day's frames pass through here. They
        // recycle each other's slots before the snapshot of a panel somebody opened.
        if (!oldest || (candidate->requestId == 0) > (oldest->requestId == 0) ||
            ((candidate->requestId == 0) == (oldest->requestId == 0) &&
             candidate->recency < oldest->recency)) oldest = candidate;
    }
    FullRenderHistory* history = freeHistory ? freeHistory : oldest;
    if (!history) return NULL;
    InterlockedIncrement(&history->sequence);
    history->used = 1;
    history->loadState = g_historyLoadState;
    history->logicalId = factory->logicalId;
    history->generation = factory->generation;
    history->recency = ++g_historyPublishSequence;
    history->count = 0;
    history->requestId = 0;
    history->durableStartOrdinal = -1;
    history->durableEndOrdinal = -1;
    history->plan = {}; // live frames, one day each
    return history;
}

void StatsRenderPublishFrame(const StatsRenderFactoryRef* factory,
                             const StatsRenderDailyFrame* frame)
{
    if (!g_historyLoadState ||
        (g_statsRuntimeFeatures.coherenceGuard && !ValidFullFrame(factory, frame)))
        return;
    // Before the first archive response, live complete days provide the initial
    // panel seed. Once a request-owned snapshot exists, live publication only
    // invalidates it: rereading cannot evict an older selected range.
    FullRenderHistory* history = BeginFullHistoryWrite(factory);
    if (history && history->requestId == 0)
    {
        int position = 0;
        while (position < history->count &&
               ((long long)history->days[position].year * 365 +
                history->days[position].day <
                (long long)frame->year * 365 + frame->day))
            ++position;
        if (position < history->count &&
            history->days[position].year == frame->year &&
            history->days[position].day == frame->day)
            history->days[position] = *frame;
        else if (history->count < STATS_RENDER_FULL_DAYS)
        {
            memmove(&history->days[position + 1], &history->days[position],
                    (size_t)(history->count - position) * sizeof(history->days[0]));
            history->days[position] = *frame;
            history->count++;
        }
        MemoryBarrier();
        InterlockedIncrement(&history->sequence);
    }
    else if (history)
        InterlockedIncrement(&history->sequence);
    InterlockedIncrement(&g_liveHistoryRevision);
}

bool StatsRenderTakeHistoryRequest(StatsRenderHistoryRequest* request)
{
    if (!request) return false;
    LONG64 currentLoad = InterlockedCompareExchange64(&g_historyLoadState, 0, 0);
    for (;;)
    {
        LONG64 tail = InterlockedCompareExchange64(&g_historyRequestTail, 0, 0);
        LONG64 head = InterlockedCompareExchange64(&g_historyRequestHead, 0, 0);
        if (tail >= head) return false;
        StatsRenderHistoryRequest candidate =
            g_historyRequests[tail % RENDER_HISTORY_REQUEST_CAPACITY];
        MemoryBarrier();
        InterlockedExchange64(&g_historyRequestTail, tail + 1);
        if (candidate.loadState != currentLoad) continue;
        *request = candidate;
        return true;
    }
}

static bool HistoryResponseMatches(const ExpectedHistoryResponse* expected,
                                   const StatsRenderHistoryRequest* response,
                                   long long loadState)
{
    return expected && expected->used && response && expected->requestId == response->requestId &&
        expected->loadState == response->loadState &&
        expected->logicalId == response->factory.logicalId &&
        expected->generation == response->factory.generation &&
        response->loadState == loadState;
}

static void ReclaimExpectedHistoryResponse(ExpectedHistoryResponse* expected,
                                           const StatsRenderHistoryRequest* response)
{
    if (expected && response && expected->used &&
        expected->requestId == response->requestId &&
        expected->loadState == response->loadState &&
        expected->logicalId == response->factory.logicalId &&
        expected->generation == response->factory.generation)
        expected->used = 0;
}

static bool HistoryResponseMatchSelfTest(void)
{
    StatsRenderHistoryRequest queue[3] = {};
    queue[0].requestId = 1; queue[0].factory.logicalId = 3;
    queue[1].requestId = 2; queue[1].factory.logicalId = 4;
    queue[2].requestId = 3; queue[2].factory.logicalId = 3;
    int tail = 0;
    if (queue[tail++].factory.logicalId != 3 ||
        queue[tail++].factory.logicalId != 4 ||
        queue[tail++].requestId != 3)
        return false; // A, B, A completes in submission order without cancellation.

    volatile LONG gate = 0;
    if (InterlockedCompareExchange(&gate, 1, 0) != 0) return false;
    if (InterlockedCompareExchange(&gate, 1, 0) == 0) return false;
    InterlockedExchange(&gate, 0);

    ExpectedHistoryResponse expected = {};
    expected.used = 1;
    expected.requestId = 7;
    expected.loadState = 12;
    expected.logicalId = 3;
    expected.generation = 2;
    StatsRenderHistoryRequest response = {};
    response.requestId = 7;
    response.loadState = 12;
    response.factory.logicalId = 3;
    response.factory.generation = 2;
    if (!HistoryResponseMatches(&expected, &response, 12)) return false;
    response.requestId = 6;
    if (HistoryResponseMatches(&expected, &response, 12)) return false;
    // Publication changes the expected ID while holding the same gate; a response
    // checked afterward must observe the new ID and reject the old snapshot.
    expected.requestId = 8;
    response.requestId = 7;
    if (HistoryResponseMatches(&expected, &response, 12)) return false;
    expected.requestId = 7;
    response.requestId = 7;
    response.loadState = 12;
    response.factory.logicalId = 3;
    response.factory.generation = 2;
    response.factory.logicalId = 4;
    if (HistoryResponseMatches(&expected, &response, 12)) return false;
    response.factory.logicalId = 3;
    response.factory.generation = 3;
    if (HistoryResponseMatches(&expected, &response, 12)) return false;
    response.factory.generation = 2;
    if (HistoryResponseMatches(&expected, &response, 14)) return false;

    ExpectedHistoryResponse sequential[RENDER_FACTORY_CAPACITY] = {};
    for (int identity = 1; identity <= RENDER_FACTORY_CAPACITY + 16; ++identity)
    {
        ExpectedHistoryResponse* slot = NULL;
        for (int i = 0; i < RENDER_FACTORY_CAPACITY; ++i)
            if (!sequential[i].used) { slot = &sequential[i]; break; }
        if (!slot) return false;
        slot->used = 1;
        slot->loadState = 12;
        slot->logicalId = identity;
        slot->generation = 1;
        slot->requestId = identity;
        response.requestId = identity;
        response.loadState = 12;
        response.factory.logicalId = identity;
        response.factory.generation = 1;
        if (!HistoryResponseMatches(slot, &response, 12)) return false;
        ReclaimExpectedHistoryResponse(slot, &response);
        if (slot->used) return false;
    }
    return true;
}

int StatsRenderReplaceHistory(const StatsRenderHistoryRequest* request,
                              long long durableStartOrdinal,
                              long long durableEndOrdinal,
                              const StatsRenderDailyFrame* frames, int count)
{
    if (!request || count < 0 || count > STATS_RENDER_FULL_DAYS ||
        (count && !frames))
        return STATS_HISTORY_REPLACE_STALE;
    if (InterlockedCompareExchange(&g_historyRequestGate, 1, 0) != 0)
        return STATS_HISTORY_REPLACE_RETRY;
    ExpectedHistoryResponse* expected = NULL;
    for (int i = 0; i < RENDER_FACTORY_CAPACITY; ++i)
        if (g_expectedHistoryResponses[i].used &&
            g_expectedHistoryResponses[i].loadState == request->loadState &&
            g_expectedHistoryResponses[i].logicalId == request->factory.logicalId &&
            g_expectedHistoryResponses[i].generation == request->factory.generation)
        {
            expected = &g_expectedHistoryResponses[i];
            break;
        }
    if (!HistoryResponseMatches(expected, request, g_historyLoadState))
    {
        InterlockedExchange(&g_historyRequestGate, 0);
        return STATS_HISTORY_REPLACE_STALE;
    }
    FullRenderHistory* history = BeginFullHistoryWrite(&request->factory);
    if (!history)
    {
        InterlockedExchange(&g_historyRequestGate, 0);
        return STATS_HISTORY_REPLACE_RETRY;
    }
    history->requestId = request->requestId;
    history->durableStartOrdinal = durableStartOrdinal;
    history->durableEndOrdinal = durableEndOrdinal;
    // Same plan as M1HistoryBeginAggregation. Keep it with the frames: neither the
    // distance between sparse points nor the number of observations gives bin width.
    HistoryBinningPlanRange(durableStartOrdinal, durableEndOrdinal, request->startOrdinal,
                            request->endOrdinal, STATS_RENDER_FULL_DAYS, &history->plan);
    history->count = count;
    if (count) memcpy(history->days, frames, (size_t)count * sizeof(*frames));
    MemoryBarrier();
    InterlockedIncrement(&history->sequence);
    ReclaimExpectedHistoryResponse(expected, request);
    InterlockedExchange(&g_historyRequestGate, 0);
    return STATS_HISTORY_REPLACE_APPLIED;
}

static bool Readable(const void* p, size_t n)
{
    return g_host && g_host->readablePtr(p, n) != 0;
}

// A number as an argument of StatsFormat.
struct TextNumber
{
    wchar_t text[32];
    explicit TextNumber(double value, int decimals = 0)
    {
        if (_snwprintf_s(text, sizeof(text) / sizeof(text[0]), _TRUNCATE, L"%.*f", decimals, value) < 0)
            wcscpy_s(text, sizeof(text) / sizeof(text[0]), L"-");
    }
    operator const wchar_t*() const { return text; }
};

// An amount that can be far below 1. A reactor at part load burns 0.00025 t a workday, and "0.0"
// or "0.000" would read as none at all, so only a zero looks like one.
static TextNumber FineNumber(double value)
{
    int decimals = 1;
    for (double unit = 1.0; value > 0.0 && value < unit && decimals < 5; unit /= 10.0) ++decimals;
    TextNumber number(value, decimals);
    if (value > 0.0 && value < 0.00001)
        wcscpy_s(number.text, sizeof(number.text) / sizeof(number.text[0]), L"<0.00001");
    return number;
}

static void PrintText(void* font, float x, float y, unsigned long colour, const wchar_t* text)
{
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, y, colour, L"%ls", text);
}

// --- What things are called -------------------------------------------------------------------
// A definition's own name is an id of the language table, whether the file gives a number ($NAME,
// 0x126DA8) or a text ($NAME_STR, 0x126E1C). The game prints the type's name through it (0x42521).
#define T_BUILDING_NAME 0x200
#define DEFINITION_LIMIT 16384
#define LABEL_CACHE 128
static struct { unsigned vectorRva, stride, nameOffset; } g_definitions;
static volatile LONG g_labelCache[LABEL_CACHE]; // the place in the list of what was asked for last, plus one

void StatsRenderSetDefinitions(unsigned vectorRva, unsigned stride, unsigned nameOffset)
{
    g_definitions = { vectorRva, stride, nameOffset };
}

void StatsResourceLabel(const char* name, wchar_t* out, size_t capacity)
{
    FriendlyResourceName(name, out, capacity);
}

static bool DefinitionLabel(const char* definition, wchar_t* out, size_t capacity)
{
    // StatsBuildingLabel guards the whole read (including the vector) with SEH.
    if (!g_exeBase || g_definitions.stride < T_BUILDING_NAME + sizeof(int)) return false;
    const unsigned char* begin = *(unsigned char**)(g_exeBase + g_definitions.vectorRva);
    const unsigned char* end = *(unsigned char**)(g_exeBase + g_definitions.vectorRva + sizeof(void*));
    if (!begin || end <= begin || (size_t)(end - begin) % g_definitions.stride ||
        (size_t)(end - begin) / g_definitions.stride > DEFINITION_LIMIT) return false;
    const LONG count = (LONG)((size_t)(end - begin) / g_definitions.stride);
    unsigned hash = 2166136261u;
    for (const char* at = definition; *at; ++at) hash = (hash ^ (unsigned char)*at) * 16777619u;
    volatile LONG* cached = &g_labelCache[hash % LABEL_CACHE];
    auto matches = [&](LONG i) {
        return strncmp((const char*)begin + (size_t)i * g_definitions.stride + g_definitions.nameOffset, definition,
                       LANE_DEFINITION_CAPACITY) == 0; };
    LONG found = InterlockedCompareExchange(cached, 0, 0) - 1;
    if (found < 0 || found >= count || !matches(found))
        for (found = 0; found < count && !matches(found); ++found) {}
    if (found >= count) return false;
    InterlockedExchange(cached, found + 1);
    const wchar_t* text = StatsGameText(*(const int*)(begin + (size_t)found * g_definitions.stride + T_BUILDING_NAME));
    if (!text) return false;
    wcsncpy_s(out, capacity, text, _TRUNCATE);
    return true;
}

void StatsBuildingLabel(const char* definition, wchar_t* out, size_t capacity)
{
    if (!out || !capacity) return;
    out[0] = 0;
    __try { if (definition && DefinitionLabel(definition, out, capacity) && out[0]) return; }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    FriendlyResourceName(definition, out, capacity); // a mod that was removed since
}

// Resolve an already-imported function out of the exe IAT. Slot must be readable
// and point at readable code; callers treat false as "disarm this lane".
static bool ResolveImport(DWORD rva, void** out)
{
    void** slot = (void**)(g_exeBase + rva);
    if (!Readable(slot, sizeof(*slot)) || !*slot || !Readable(*slot, 1)) return false;
    *out = *slot;
    return true;
}

// These resources are mutable, so neither a page cache nor a one-time probe
// is safe. Touch the word the old readability test covered under SEH.
static bool DrawResourceReady(const void* p)
{
    if (!StatsSampleRange(p, sizeof(void*))) return false;
    (void)*(const volatile ULONG_PTR*)p;
    return true;
}

static __declspec(noinline) bool ProbeGraphGlobals(void)
{
    if (InterlockedCompareExchange(&g_graphEnabled, 0, 0) < 0) return false;

    const DWORD pointerGlobals[] = {
        P_RENDER_CONTEXT, P_RENDER_STATE, P_WHITE_TEXTURE,
    };
    for (size_t i = 0; i < sizeof(pointerGlobals) / sizeof(pointerGlobals[0]); i++)
    {
        void** slot = (void**)(g_exeBase + pointerGlobals[i]);
        if (!StatsSampleRange(slot, sizeof(*slot)) || !DrawResourceReady(*slot))
        {
            if (InterlockedCompareExchange(&g_graphUnavailableLogged, 1, 0) == 0)
                g_host->log("stats M3 graph global exe+0x%X unavailable - native graph pending",
                            pointerGlobals[i]);
            return false;
        }
    }

    void* whiteTexture = *(void**)(g_exeBase + P_WHITE_TEXTURE);
    void** whiteVtable = *(void***)whiteTexture;
    if (!StatsSampleRange(whiteVtable, 0x70 + sizeof(void*)) || !whiteVtable[0x70 / 8] ||
        !StatsSampleRange(whiteVtable[0x70 / 8], 1))
    {
        if (InterlockedCompareExchange(&g_graphUnavailableLogged, 1, 0) == 0)
            g_host->log("stats M3 white texture bind target unavailable - native graph pending");
        return false;
    }

    (void)*(const volatile unsigned char*)whiteVtable[0x70 / 8];
    if (InterlockedCompareExchange(&g_graphEnabled, 1, 0) == 0)
        g_host->log("stats M3 native graph globals ready");
    return true;
}

static __declspec(noinline) bool GraphGlobalsReady(void)
{
    __try { return ProbeGraphGlobals(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; } // not ready yet
}

static float LayoutFloat(DWORD rva)
{
    return *(float*)(g_exeBase + rva);
}

static bool FindFactory(void* building, StatsRenderFactoryRef* result)
{
    for (int attempt = 0; attempt < 4; attempt++)
    {
        LONG index = InterlockedCompareExchange(&g_publishedFactorySnapshot, 0, 0);
        if (index < 0 || index > 1) return false;
        RenderFactorySnapshot* snapshot = &g_factorySnapshots[index];
        LONG before = InterlockedCompareExchange(&snapshot->sequence, 0, 0);
        if (before & 1) continue;
        int count = snapshot->count;
        if (count < 0 || count > STATS_RENDER_FACTORY_CAPACITY) continue;

        const int at = snapshot->byBuilding.find(building);
        const bool found = at >= 0 && at < count && snapshot->factories[at].building == building;
        StatsRenderFactoryRef candidate;
        if (found) candidate = snapshot->factories[at];
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&snapshot->sequence, 0, 0);
        if (before != after || (after & 1)) continue;
        if (found) *result = candidate;
        return found;
    }
    return false;
}

static bool IsSeriesActive(const RenderSeries* series)
{
    for (int attempt = 0; attempt < 4; attempt++)
    {
        LONG index = InterlockedCompareExchange(&g_publishedFactorySnapshot, 0, 0);
        if (index < 0 || index > 1) return false;
        RenderFactorySnapshot* snapshot = &g_factorySnapshots[index];
        LONG before = InterlockedCompareExchange(&snapshot->sequence, 0, 0);
        if (before & 1) continue;
        int count = snapshot->count;
        if (count < 0 || count > STATS_RENDER_FACTORY_CAPACITY) continue;

        bool active = false;
        for (int i = 0; i < count; i++)
        {
            const StatsRenderFactoryRef* factory = &snapshot->factories[i];
            if (factory->loadState == series->loadState &&
                factory->logicalId == series->logicalId &&
                factory->generation == series->generation &&
                factory->primaryOutputResource == series->resource)
            {
                active = true;
                break;
            }
        }
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&snapshot->sequence, 0, 0);
        if (before == after && !(after & 1)) return active;
    }
    return true; // An unstable mapping is never permission to evict.
}

static int CopyHistory(const StatsRenderFactoryRef* factory, RenderDay* days, int capacity)
{
    for (int i = 0; i < RENDER_SERIES_CAPACITY; i++)
    {
        RenderSeries* series = &g_series[i];
        for (int attempt = 0; attempt < 4; attempt++)
        {
            LONG before = InterlockedCompareExchange(&series->sequence, 0, 0);
            if (before & 1) continue;
            if (!series->used || series->loadState != factory->loadState ||
                series->logicalId != factory->logicalId ||
                series->generation != factory->generation ||
                series->resource != factory->primaryOutputResource)
                break;

            int count = series->count;
            int start = series->start;
            if (count < 0 || count > RENDER_HISTORY_DAYS || start < 0 ||
                start >= RENDER_HISTORY_DAYS)
                break;
            if (count > capacity) count = capacity;
            for (int day = 0; day < count; day++)
                days[day] = series->days[(start + day) % RENDER_HISTORY_DAYS];
            MemoryBarrier();
            LONG after = InterlockedCompareExchange(&series->sequence, 0, 0);
            if (before == after && !(after & 1)) return count;
        }
    }
    return 0;
}

static int CopyFullHistory(const StatsRenderFactoryRef* factory,
                            StatsRenderDailyFrame* days, int capacity,
                            long long* durableStartOrdinal,
                            long long* durableEndOrdinal)
{
    if (durableStartOrdinal) *durableStartOrdinal = -1;
    if (durableEndOrdinal) *durableEndOrdinal = -1;
    for (int i = 0; i < RENDER_FACTORY_CAPACITY; i++)
    {
        FullRenderHistory* history = &g_fullHistory[i];
        for (int attempt = 0; attempt < 4; attempt++)
        {
            LONG before = InterlockedCompareExchange(&history->sequence, 0, 0);
            if (before & 1) continue;
            if (!history->used || history->loadState != factory->loadState ||
                history->logicalId != factory->logicalId ||
                history->generation != factory->generation)
                break;
            int count = history->count;
            long long durableStart = history->durableStartOrdinal;
            long long durableEnd = history->durableEndOrdinal;
            const HistoryBinningPlan plan = history->plan;
            if (count < 0 || count > STATS_RENDER_FULL_DAYS) break;
            if (count > capacity) count = capacity;
            memcpy(days, history->days, (size_t)count * sizeof(*days));
            MemoryBarrier();
            LONG after = InterlockedCompareExchange(&history->sequence, 0, 0);
            if (before == after && !(after & 1))
            {
                if (durableStartOrdinal) *durableStartOrdinal = durableStart;
                if (durableEndOrdinal) *durableEndOrdinal = durableEnd;
                g_fullFramePlanScratch = plan;
                return count;
            }
        }
    }
    return 0;
}

static bool DrawGraphSegments(const RenderDay* days, int count,
                              float x, float y, float width, float height,
                              float dpi, double minimum, double maximum,
                              const C3DColor* color, float thickness, bool dashed,
                              float verticalOffset)
{
    if (count < 2 || !color || !GraphGlobalsReady()) return false;
    if (!_finite(x) || !_finite(y) || !_finite(width) || !_finite(height) ||
        !_finite(dpi) || width <= 0.0f || height <= 0.0f || dpi <= 0.0f)
        return false;

    bool allZero = maximum <= minimum;
    if (allZero) maximum = minimum + 1.0;
    double range = maximum - minimum;

    long long firstOrdinal = (long long)days[0].year * 365 + days[0].day;
    long long lastOrdinal = (long long)days[count - 1].year * 365 + days[count - 1].day;
    long long span = lastOrdinal - firstOrdinal;
    if (span <= 0) return false;
    int segmentCount = STATS_DRAW_FULL_POLYLINE ? count - 1 : 1;
    if (g_graphLadderSegments > 0 && g_graphLadderSegments < segmentCount)
        segmentCount = g_graphLadderSegments;
    bool drewSegment = false;
    int submitted = 0;
    int issued = 0;
    int skipped = 0;
    int skippedAbsent = 0;
    int skippedNonForward = 0;
    bool earlyReturn = false;

    __try
    {
        for (int i = 0; i < segmentCount; i++)
        {
            long long ordinal0 = (long long)days[i].year * 365 + days[i].day;
            long long ordinal1 = (long long)days[i + 1].year * 365 + days[i + 1].day;
            long long ordinalDelta = ordinal1 - ordinal0;
            if (!days[i].present || !days[i + 1].present || ordinalDelta <= 0)
            {
                ++skipped;
                if (!days[i].present || !days[i + 1].present) ++skippedAbsent;
                if (ordinalDelta <= 0) ++skippedNonForward;
                continue;
            }
            // A new runtime epoch only means the game/plugin was restarted. The
            // calendar establishes timeline continuity; a forward gap is drawn as
            // an explicitly partial connector rather than a fabricated data row.
            bool inferredGap = ordinalDelta > 1;
            GraphSegmentCommand command = {};
            command.drawEndpoints = false;
            command.x0 = x + width * (float)(ordinal0 - firstOrdinal) / (float)span;
            command.y0 = allZero ? y + height
                : y + height - (float)((days[i].quantity - minimum) / range) * height;
            command.x1 = x + width * (float)(ordinal1 - firstOrdinal) / (float)span;
            command.y1 = allZero ? y + height
                : y + height - (float)((days[i + 1].quantity - minimum) / range) * height;
            if (g_graphLadderSegments > 0 && g_graphLadderShape == 1)
                command.y0 = command.y1 = y + height * 0.5f;
            else if (g_graphLadderSegments > 0 && g_graphLadderShape == 2)
            {
                command.y0 = y + height * ((i & 1) ? 0.8f : 0.2f);
                command.y1 = y + height * ((i & 1) ? 0.2f : 0.8f);
            }
            if (!allZero)
            {
                command.y0 += verticalOffset;
                command.y1 += verticalOffset;
            }
            // Factory modeled inputs use the legacy short-stroke treatment. An
            // inferred calendar gap instead needs to reach its known endpoint.
            if (dashed && !inferredGap)
            {
                command.x1 = command.x0 + (command.x1 - command.x0) * 0.62;
                command.y1 = command.y0 + (command.y1 - command.y0) * 0.62;
            }
            command.color = *color;
            command.thickness = thickness * dpi;
            if (inferredGap)
            {
                // Continuous, but visibly estimated: no row is added to the archive.
                command.color.a *= 0.55f;
                command.thickness *= 0.60f;
            }
            if (!_finite(command.x0) || !_finite(command.y0) ||
                !_finite(command.x1) || !_finite(command.y1) ||
                command.x1 <= command.x0 || !_finite(command.thickness) ||
                command.thickness <= 0.0f)
            {
                earlyReturn = true;
                if (g_graphLadderSegments > 0 &&
                    InterlockedIncrement(&g_graphLadderLogCount) <= GRAPH_LADDER_LOG_CAP)
                    g_host->log("stats GRAPH_LADDER chart=(%.0f,%.0f %.0fx%.0f) shape=%d "
                                 "submitted=%d issued=%d early=1 skipped=%d absent=%d nonforward=%d at=%d",
                                 (double)x, (double)y, (double)width, (double)height,
                                 g_graphLadderShape, submitted, issued, skipped,
                                 skippedAbsent, skippedNonForward, i);
                return false;
            }
            ++submitted;
            g_drawGraphSegment(NULL, &command);
            ++issued;
            drewSegment = true;
        }
        if (g_graphLadderSegments > 0 &&
            InterlockedIncrement(&g_graphLadderLogCount) <= GRAPH_LADDER_LOG_CAP)
            g_host->log("stats GRAPH_LADDER chart=(%.0f,%.0f %.0fx%.0f) shape=%d "
                         "submitted=%d issued=%d early=%d skipped=%d absent=%d nonforward=%d",
                         (double)x, (double)y, (double)width, (double)height,
                         g_graphLadderShape, submitted, issued, earlyReturn ? 1 : 0, skipped,
                         skippedAbsent, skippedNonForward);
        return drewSegment;
    }
    __except (g_host->faultFilter("stats graph segment", GetExceptionInformation()))
    {
        g_host->log("stats M3 native graph disabled after a fault; text fallback remains active");
        InterlockedExchange(&g_graphEnabled, -1);
        return false;
    }
}

static void DrawGraphRule(float x0, float x1, float y, float dpi)
{
    if (!GraphGlobalsReady()) return;
    GraphSegmentCommand command = {};
    command.x0 = x0;
    command.y0 = y;
    command.x1 = x1;
    command.y1 = y;
    command.color = { 0.46f, 0.40f, 0.36f, 0.24f };
    command.thickness = 0.75f * dpi;
    __try
    {
        g_drawGraphSegment(NULL, &command);
    }
    __except (g_host->faultFilter("stats graph rule", GetExceptionInformation()))
    {
        InterlockedExchange(&g_graphEnabled, -1);
    }
}

static void DrawSectionRule(float x, float y, float width, float dpi)
{
    DrawGraphRule(x, x + width, y, dpi);
    if (!GraphGlobalsReady()) return;
    GraphSegmentCommand command = {};
    command.x0 = x;
    command.y0 = y;
    command.x1 = x + dpi * 64.0f;
    command.y1 = y;
    command.color = { 0.62f, 0.27f, 0.07f, 0.70f };
    command.thickness = dpi * 1.5f;
    __try
    {
        g_drawGraphSegment(NULL, &command);
    }
    __except (g_host->faultFilter("stats section rule", GetExceptionInformation()))
    {
        InterlockedExchange(&g_graphEnabled, -1);
    }
}

static void DrawGraphTick(float x, float y, float dpi)
{
    if (!GraphGlobalsReady()) return;
    GraphSegmentCommand command = {};
    command.x0 = x;
    command.y0 = y;
    command.x1 = x;
    command.y1 = y + dpi * 5.0f;
    command.color = { 0.46f, 0.40f, 0.36f, 0.55f };
    command.thickness = dpi;
    __try
    {
        g_drawGraphSegment(NULL, &command);
    }
    __except (g_host->faultFilter("stats graph tick", GetExceptionInformation()))
    {
        InterlockedExchange(&g_graphEnabled, -1);
    }
}

// The date the cursor is on.
static void DrawGraphMarker(float x, float y, float height, float dpi)
{
    if (!GraphGlobalsReady()) return;
    GraphSegmentCommand command = {};
    command.x0 = command.x1 = x;
    command.y0 = y;
    command.y1 = y + height;
    command.color = { 0.62f, 0.27f, 0.07f, 0.55f };
    command.thickness = dpi;
    __try
    {
        g_drawGraphSegment(NULL, &command);
    }
    __except (g_host->faultFilter("stats graph marker", GetExceptionInformation()))
    {
        InterlockedExchange(&g_graphEnabled, -1);
    }
}

static void DrawControlOutline(float x, float y, float width, float height, float dpi,
                               bool selected)
{
    if (!GraphGlobalsReady()) return;
    const C3DColor color = selected
        ? kChartControlTheme.selectedBorder : kChartControlTheme.border;
    const float coordinates[4][4] = {
        { x, y, x + width, y },
        { x + width, y, x + width, y + height },
        { x + width, y + height, x, y + height },
        { x, y + height, x, y }
    };
    __try
    {
        for (int edge = 0; edge < 4; edge++)
        {
            GraphSegmentCommand command = {};
            command.x0 = coordinates[edge][0];
            command.y0 = coordinates[edge][1];
            command.x1 = coordinates[edge][2];
            command.y1 = coordinates[edge][3];
            command.color = color;
            command.thickness = (selected ? 1.25f : 0.75f) * dpi;
            g_drawGraphSegment(NULL, &command);
        }
        const float bevel[4][4] = {
            { x + dpi, y + dpi, x + width - dpi, y + dpi },
            { x + dpi, y + dpi, x + dpi, y + height - dpi },
            { x + width - dpi, y + dpi, x + width - dpi, y + height - dpi },
            { x + dpi, y + height - dpi, x + width - dpi, y + height - dpi },
        };
        for (int edge = 0; edge < 4; ++edge)
        {
            GraphSegmentCommand command = {};
            command.x0 = bevel[edge][0];
            command.y0 = bevel[edge][1];
            command.x1 = bevel[edge][2];
            command.y1 = bevel[edge][3];
            command.color = edge < 2 ? kChartControlTheme.highlight
                                     : kChartControlTheme.shadow;
            command.thickness = 0.55f * dpi;
            g_drawGraphSegment(NULL, &command);
        }
    }
    __except (g_host->faultFilter("stats date control outline", GetExceptionInformation()))
    {
        InterlockedExchange(&g_graphEnabled, -1);
    }
}

static void DrawControlFill(float x, float y, float width, float height, float dpi,
                            bool selected)
{
    if (!GraphGlobalsReady()) return;
    GraphSegmentCommand command = {};
    command.x0 = x + dpi;
    command.y0 = y + height * 0.5f;
    command.x1 = x + width - dpi;
    command.y1 = command.y0;
    command.color = selected
        ? kChartControlTheme.selectedFill : kChartControlTheme.fill;
    command.thickness = height - dpi * 2.0f;
    __try
    {
        g_drawGraphSegment(NULL, &command);
    }
    __except (g_host->faultFilter("stats date control fill", GetExceptionInformation()))
    {
        InterlockedExchange(&g_graphEnabled, -1);
    }
}

static bool TooltipMeasureArmed(void* font);
static bool MeasureLineW(void* font, const wchar_t* text, float* w, float* h);

// The same glyph bounds serve the dashboard and the building windows. C3D rounds
// the font size, not each glyph advance (e.g. the 17px font at DPI 1.5 is 26px).
static float GlyphWidth(const wchar_t* text, float size)
{
    int units = 0;
    for (; *text; ++text) units += StatsFontBounds::Advance(*text, text[1]);
    return (float)units * size / 64.0f;
}

static float PanelWidth(void* font, const wchar_t* text, float dpi, float* height = NULL)
{
    float w, h;
    if (!TooltipMeasureArmed(font) || !MeasureLineW(font, text, &w, &h) || h <= 0.0f)
    {
        const bool small = font == AxisFontOr(NULL);
        h = floorf((small ? 17.0f : 22.0f) * dpi + 0.5f);
        w = GlyphWidth(text, h);
    }
    if (height) *height = h;
    return w;
}

// Prefer a whole line in the smaller font. Only custom/oversize labels should
// reach the last resort; never truncate the text used to build the tooltip.
static float PanelLabel(void* font, float x, float y, float width, float height, float dpi,
                       unsigned long colour, const wchar_t* text, bool center = true)
{
    float h;
    float w = PanelWidth(font, text, dpi, &h);
    if (w > width)
    {
        font = AxisFontOr(font);
        w = PanelWidth(font, text, dpi, &h);
    }
    wchar_t clipped[320];
    if (w > width)
    {
        wcsncpy_s(clipped, _countof(clipped) - 3, text, _TRUNCATE);
        size_t keep = wcslen(clipped);
        do
        {
            if (!keep) return x;
            --keep;
            if (keep && clipped[keep - 1] >= 0xD800 && clipped[keep - 1] <= 0xDBFF) --keep;
            wcscpy_s(clipped + keep, _countof(clipped) - keep, L"...");
            w = PanelWidth(font, clipped, dpi, &h);
        } while (w > width);
        text = clipped;
    }
    const float left = center ? x + (width - w) * 0.5f : x;
    PrintText(font, left, y + (height - h) * 0.5f, colour, text);
    return left;
}

// Decoration shares the guarded graph primitive. Losing it must leave text and
// the native click targets intact.
static void PanelStrip(float x, float y, float width, float height, C3DColor colour)
{
    if (!(width > 0 && height > 0) || !g_drawGraphSegment || !GraphGlobalsReady()) return;
    GraphSegmentCommand line = {};
    line.x0 = x;
    line.x1 = x + width;
    line.y0 = line.y1 = y + height * 0.5f;
    line.thickness = height;
    line.color = colour;
    __try { g_drawGraphSegment(NULL, &line); }
    __except (g_host->faultFilter("stats panel strip", GetExceptionInformation()))
    {
        InterlockedExchange(&g_graphEnabled, -1);
    }
}

static float PanelHeading(void* font, float x, float y, float width, float height, float dpi,
                         const wchar_t* text)
{
    PanelStrip(x, y, width, height, kPanelBand);
    PanelStrip(x, y + height - dpi, width, dpi, kPanelBorder);
    return PanelLabel(font, x + dpi, y, width - 2 * dpi, height, dpi, PANEL_LABEL_COLOUR, text);
}

// Latest value only, in the 58px axis gutter between maximum and zero. A
// missing capacity isn't a zero fill. Never let an overfull load widen the bar.
static void FillIndicator(float x, float graphY, float graphHeight, float dpi, double ratio)
{
    if (!_finite(ratio) || ratio < 0.0) return;
    const float width = 44.0f * dpi, height = 4.0f * dpi;
    const float y = graphY + (graphHeight - height) * 0.5f;
    PanelStrip(x, y, width, height, kPanelBand);
    PanelStrip(x, y, width * (float)(ratio < 1.0 ? ratio : 1.0), height, kCrimson);
}

static bool CoincidentCurves(const RenderDay* a, const RenderDay* b, int count)
{
    int compared = 0;
    for (int day = 0; day < count; day++)
    {
        if (a[day].present != b[day].present) return false;
        if (!a[day].present) continue;
        double difference = a[day].quantity - b[day].quantity;
        if (difference < 0.0) difference = -difference;
        if (difference > 0.002) return false;
        compared++;
    }
    return compared >= 2;
}

static bool ReclaimExpectedForEvictedState(const ChartInteractionState* state)
{
    if (!state || !state->used || !state->requestId) return true;
    if (InterlockedCompareExchange(&g_historyRequestGate, 1, 0) != 0) return false;
    for (int i = 0; i < RENDER_FACTORY_CAPACITY; ++i)
    {
        ExpectedHistoryResponse* expected = &g_expectedHistoryResponses[i];
        if (expected->used && expected->requestId == state->requestId &&
            expected->loadState == state->loadState &&
            expected->logicalId == state->logicalId &&
            expected->generation == state->generation)
        {
            expected->used = 0;
            break;
        }
    }
    InterlockedExchange(&g_historyRequestGate, 0);
    return true;
}

static ChartInteractionState* FindChartInteraction(long long loadState, int logicalId,
                                                   int generation, int domain)
{
    ChartInteractionState* freeState = NULL;
    ChartInteractionState* staleState = NULL;
    ChartInteractionState* oldest = NULL;
    for (int i = 0; i < RENDER_FACTORY_CAPACITY; i++)
    {
        ChartInteractionState* state = &g_chartInteraction[i];
        if (!state->used)
        {
            if (!freeState) freeState = state;
            continue;
        }
        if (state->domain == domain && state->loadState == loadState &&
            state->logicalId == logicalId && state->generation == generation)
        {
            state->recency = ++g_interactionRecency;
            return state;
        }
        if (state->loadState != loadState && !staleState) staleState = state;
        if (!oldest || state->recency < oldest->recency) oldest = state;
    }
    if (!freeState) freeState = staleState;
    if (!freeState) freeState = oldest;
    if (!freeState) return NULL;
    if (!ReclaimExpectedForEvictedState(freeState)) return NULL;
    memset(freeState, 0, sizeof(*freeState));
    freeState->used = 1;
    freeState->domain = domain;
    freeState->loadState = loadState;
    freeState->logicalId = logicalId;
    freeState->generation = generation;
    freeState->recency = ++g_interactionRecency;
    // The trailing twelve months, not "All" (5). The owner asked for this and
    // the measured numbers say it is now worth doing: on a 981-day archive the
    // full span draws 62 buckets and a year draws 22 of them.
    //
    // BE PRECISE ABOUT WHAT THIS BUYS, because it is not more detail. The
    // push-model lanes hold ONE pre-binned ring over the whole durable span, so
    // "All" and this default resolve at the SAME bucket width - a year shows 22
    // of the same buckets rather than 22 finer ones. The gain is legibility:
    // recent history stops being squeezed into a third of the plot beside years
    // the player is not asking about. Nobody should later "optimise" this
    // expecting daily points to appear; only a reread at the narrower range
    // could do that, and only the factory lane has a channel for one. The
    // factory, which does, genuinely gets finer frames here (365 days bins to
    // width 4 against the full span's coarser choice).
    //
    // "All" stays one click away and is what proves the archive is intact.
    freeState->datePreset = CHART_DEFAULT_DATE_PRESET;
    return freeState;
}

static void DrawExpandedPrimaryChart(const RenderDay* days, int count, double maximum,
                                     int unitKind, void* font, float x, float y, float dpi)
{
    float plotX = x + dpi * 42.0f;
    float plotY = y + dpi * 30.0f;
    float plotWidth = dpi * 480.0f;
    float plotHeight = dpi * 110.0f;

    PanelHeading(font, x, y, dpi * 522, dpi * 25, dpi, L"Modeled primary output - 32 days");
    if (g_statsRuntimeFeatures.unitAxis)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, plotY,
                           PANEL_AXIS_COLOUR, L"%.1f %ls", maximum, DailyFlowUnit(unitKind));
    else
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, plotY,
                           PANEL_AXIS_COLOUR, L"%.1f", maximum);
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x,
                       plotY + plotHeight - dpi * 16.0f,
                       PANEL_AXIS_COLOUR, L"%ls", L"0");

    if (count >= 2)
    {
        const C3DColor outputColor = { 0.32f, 0.025f, 0.015f, 1.0f };
        bool drawn = DrawGraphSegments(days, count, plotX, plotY,
                                       plotWidth, plotHeight, dpi, 0.0, maximum,
                                       &outputColor, 3.25f, false, 0.0f);
        if (!drawn)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, plotX,
                               plotY + plotHeight * 0.45f,
                               PANEL_DATA_COLOUR, L"%ls", L"History unavailable");
        else
        {
            TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_OUTPUT, NULL,
                           plotX, plotY, plotX + plotWidth, plotY + plotHeight);
            TooltipHitPoint(days, count, plotX, plotY, plotWidth, plotHeight, dpi,
                            DailyFlowUnit(unitKind), SPARK_PRECISION);
        }
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, plotX,
                           plotY + plotHeight + dpi * 4.0f,
                           PANEL_AXIS_COLOUR, L"%d/%03d",
                           days[0].year, days[0].day + 1);
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font,
                           plotX + plotWidth - dpi * 58.0f,
                           plotY + plotHeight + dpi * 4.0f,
                           PANEL_AXIS_COLOUR, L"%d/%03d",
                           days[count - 1].year, days[count - 1].day + 1);
    }
    else
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, plotX,
                           plotY + plotHeight * 0.45f,
                            PANEL_DATA_COLOUR, L"%ls", L"Collecting daily data...");
}

static void DrawExpandedFullChart(const StatsRenderFactoryRef* factory,
                                  const StatsRenderDailyFrame* frames, int count,
                                  const ChartInteractionState* state,
                                  void* font, float x, float y, float dpi)
{
    if (count <= 0) return;
    int availableCount = factory->outputCount + factory->inputCount + 2;
    int selected[6];
    int selectedCount = 0;
    for (int series = 0; series < availableCount && selectedCount < 6; series++)
    {
        bool modeledInput = series >= factory->outputCount &&
                            series < factory->outputCount + factory->inputCount;
        if (!modeledInput && (state->selectionMask & (1ULL << series)))
            selected[selectedCount++] = series;
    }

    memset(g_expandedChartScratch, 0, sizeof(g_expandedChartScratch));
    RenderDay (*values)[STATS_RENDER_FULL_DAYS] = g_expandedChartScratch;
    int unitKeys[6] = {};
    double denominators[6] = {};
    double latestReal[6] = {};
    double legendScale[6] = {};
    bool hasValue[6] = {};
    for (int selectedIndex = 0; selectedIndex < selectedCount; selectedIndex++)
    {
        int series = selected[selectedIndex];
        if (series < factory->outputCount) unitKeys[selectedIndex] = factory->outputs[series].unitKind;
        else if (series < factory->outputCount + factory->inputCount)
            unitKeys[selectedIndex] = factory->inputs[series - factory->outputCount].unitKind;
        else if (series == factory->outputCount + factory->inputCount) unitKeys[selectedIndex] = 100;
        else unitKeys[selectedIndex] = 101;
        if (unitKeys[selectedIndex] == STATS_UNIT_UNKNOWN)
            unitKeys[selectedIndex] = 1000 + series;

        for (int day = 0; day < count; day++)
        {
            RenderDay* value = &values[selectedIndex][day];
            value->year = frames[day].year;
            value->day = frames[day].day;
            value->epochHash = frames[day].epochHash;
            if (series < factory->outputCount)
            {
                for (int metric = 0; metric < frames[day].outputCount; metric++)
                    if (frames[day].outputs[metric].descriptorSlot == series)
                    {
                        value->quantity = frames[day].outputs[metric].quantity;
                        value->present = 1;
                        break;
                    }
            }
            else if (series < factory->outputCount + factory->inputCount)
            {
                int slot = series - factory->outputCount;
                for (int metric = 0; metric < frames[day].inputCount; metric++)
                    if (frames[day].inputs[metric].descriptorSlot == slot)
                    {
                        value->quantity = frames[day].inputs[metric].quantity;
                        value->present = 1;
                        break;
                    }
            }
            else if (series == factory->outputCount + factory->inputCount)
            {
                value->quantity = frames[day].workers;
                value->present = 1;
            }
            else
            {
                value->quantity = frames[day].factor * 100.0f;
                value->present = 1;
            }
            if (value->present)
            {
                hasValue[selectedIndex] = true;
                if (value->quantity > denominators[selectedIndex])
                    denominators[selectedIndex] = value->quantity;
            }
        }
        for (int day = count - 1; day >= 0; day--)
            if (values[selectedIndex][day].present)
            {
                latestReal[selectedIndex] = values[selectedIndex][day].quantity;
                break;
            }
        legendScale[selectedIndex] = denominators[selectedIndex];
        if (unitKeys[selectedIndex] == 100)
            legendScale[selectedIndex] = frames[count - 1].workersNeeded;
        else if (unitKeys[selectedIndex] == 101)
            legendScale[selectedIndex] = 100.0;
    }

    bool homogeneous = selectedCount > 0;
    for (int i = 1; i < selectedCount; i++)
        if (unitKeys[i] != unitKeys[0]) homogeneous = false;
    double axisMinimum = 0.0;
    double axisMaximum = 0.0;
    double displayMaximum = axisMaximum;
    if (homogeneous)
    {
        for (int i = 0; i < selectedCount; i++)
            if (denominators[i] > axisMaximum) axisMaximum = denominators[i];
        displayMaximum = axisMaximum;
        if (axisMaximum <= 0.0) axisMaximum = 1.0;
    }
    else
    {
        for (int selectedIndex = 0; selectedIndex < selectedCount; selectedIndex++)
        {
            int series = selected[selectedIndex];
            for (int day = 0; day < count; day++)
            {
                if (unitKeys[selectedIndex] != 100 && unitKeys[selectedIndex] != 101)
                {
                    double scale = denominators[selectedIndex] > 0.0
                        ? denominators[selectedIndex] : 1.0;
                    values[selectedIndex][day].quantity /= scale;
                }
                else if (unitKeys[selectedIndex] == 100)
                    values[selectedIndex][day].quantity = frames[day].workersNeeded > 0.0f
                        ? frames[day].workers / frames[day].workersNeeded : 0.0;
                else if (series == factory->outputCount + factory->inputCount + 1)
                    values[selectedIndex][day].quantity = frames[day].factor;
                if (values[selectedIndex][day].present)
                {
                    if (values[selectedIndex][day].quantity > axisMaximum)
                        axisMaximum = values[selectedIndex][day].quantity;
                }
            }
        }
        axisMaximum = 1.0;
        displayMaximum = 1.0;
    }

    float plotX = x + dpi * 42.0f;
    float plotY = y + dpi * 30.0f;
    float plotWidth = dpi * 480.0f;
    float plotHeight = dpi * 125.0f;
    const wchar_t* axisUnit = L"Relative (%)";
    if (homogeneous && selectedCount)
    {
        if (unitKeys[0] == STATS_UNIT_MASS) axisUnit = L"t/day";
        else if (unitKeys[0] == STATS_UNIT_VOLUME) axisUnit = L"m3/day";
        else if (unitKeys[0] == STATS_UNIT_ELECTRIC) axisUnit = L"MWh/day";
        else if (unitKeys[0] == STATS_UNIT_HEAT) axisUnit = L"GJ/day";
        else if (unitKeys[0] == STATS_UNIT_COUNT) axisUnit = L"units/day";
        else if (unitKeys[0] == 100) axisUnit = L"Workers";
        else if (unitKeys[0] == 101) axisUnit = L"%";
        else axisUnit = L"unit unknown";
    }
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, y, PANEL_LABEL_COLOUR,
                       L"%ls", L"Modeled performance estimates");
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x + dpi * 365.0f, y,
                       PANEL_AXIS_COLOUR, L"%ls", axisUnit);
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, plotY,
                       PANEL_AXIS_COLOUR, L"%.1f", homogeneous ? displayMaximum
                                                               : displayMaximum * 100.0);
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x,
                       plotY + plotHeight * 0.5f - dpi * 8.0f,
                       PANEL_AXIS_COLOUR, L"%.1f",
                       homogeneous ? (displayMaximum + axisMinimum) * 0.5
                                   : (displayMaximum + axisMinimum) * 50.0);
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x,
                       plotY + plotHeight - dpi * 16.0f,
                       PANEL_AXIS_COLOUR, L"%.1f", homogeneous ? axisMinimum
                                                                : axisMinimum * 100.0);

    float traceOffset[6] = {};
    bool grouped[6] = {};
    for (int first = 0; first < selectedCount; first++)
    {
        if (grouped[first]) continue;
        int members[6] = { first };
        int memberCount = 1;
        for (int candidate = first + 1; candidate < selectedCount; candidate++)
            if (!grouped[candidate] &&
                CoincidentCurves(values[first], values[candidate], count))
                members[memberCount++] = candidate;
        if (memberCount < 2) continue;
        for (int rank = 0; rank < memberCount; rank++)
        {
            int member = members[rank];
            grouped[member] = true;
            traceOffset[member] = ((float)rank - (float)(memberCount - 1) * 0.5f) *
                                  5.0f * dpi;
        }
    }

    DrawGraphRule(plotX, plotX + plotWidth, plotY, dpi);
    DrawGraphRule(plotX, plotX + plotWidth, plotY + plotHeight * 0.5f, dpi);
    DrawGraphRule(plotX, plotX + plotWidth, plotY + plotHeight, dpi);

    bool drew = false;
    for (int i = 0; i < selectedCount; i++)
    {
        C3DColor color = SeriesColor(factory, selected[i]);
        bool dashed = selected[i] >= factory->outputCount &&
                      selected[i] < factory->outputCount + factory->inputCount;
        drew = DrawGraphSegments(values[i], count, plotX, plotY, plotWidth, plotHeight,
                                 dpi, axisMinimum, axisMaximum, &color, 2.25f, dashed,
                                 traceOffset[i]) || drew;
    }
    if (!drew)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, plotX,
                           plotY + plotHeight * 0.45f,
                           PANEL_DATA_COLOUR, L"%ls", L"History unavailable");

    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, plotX,
                       plotY + plotHeight + dpi * 4.0f,
                       PANEL_AXIS_COLOUR, L"%d/%03d", frames[0].year, frames[0].day + 1);
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font,
                       plotX + plotWidth - dpi * 58.0f,
                       plotY + plotHeight + dpi * 4.0f,
                       PANEL_AXIS_COLOUR, L"%d/%03d",
                       frames[count - 1].year, frames[count - 1].day + 1);
    long long firstOrdinal = (long long)frames[0].year * 365 + frames[0].day;
    long long lastOrdinal = (long long)frames[count - 1].year * 365 + frames[count - 1].day;
    long long span = lastOrdinal - firstOrdinal;
    if (span > 0)
        for (int day = 0; day + 1 < count; day++)
        {
            long long ordinal0 = (long long)frames[day].year * 365 + frames[day].day;
            long long ordinal1 = (long long)frames[day + 1].year * 365 + frames[day + 1].day;
            bool dateGap = ordinal1 - ordinal0 > 1;
            if (!dateGap) continue;
            float markerX = plotX + plotWidth * (float)(ordinal1 - firstOrdinal) / (float)span;
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, markerX,
                               plotY + plotHeight - dpi * 18.0f,
                               PANEL_AXIS_COLOUR, L"%ls", L"...");
        }

    if (!selectedCount)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, plotX,
                           plotY + plotHeight * 0.45f,
                           PANEL_DATA_COLOUR, L"%ls", L"Select a series below");
    float legendY = y + dpi * 185.0f;
    for (int i = 0; i < selectedCount; i++)
    {
        int series = selected[i];
        int column = i % 2;
        int row = i / 2;
        float legendX = x + dpi * 270.0f * (float)column;
        float entryY = legendY + dpi * 20.0f * (float)row;
        wchar_t name[24] = {};
        const char* sourceName = NULL;
        const wchar_t* direction = L"";
        int displayUnit = STATS_UNIT_UNKNOWN;
        if (series < factory->outputCount)
        {
            sourceName = factory->outputs[series].name;
            displayUnit = factory->outputs[series].unitKind;
            direction = L"estimate";
        }
        else if (series < factory->outputCount + factory->inputCount)
        {
            sourceName = factory->inputs[series - factory->outputCount].name;
            displayUnit = factory->inputs[series - factory->outputCount].unitKind;
            direction = L"estimate";
        }
        if (sourceName)
        {
            FriendlyResourceName(sourceName, name, sizeof(name) / sizeof(name[0]));
        }
        else if (unitKeys[i] == 100)
        {
            wcscpy_s(name, sizeof(name) / sizeof(name[0]), L"Workers");
            displayUnit = 100;
        }
        else
        {
            wcscpy_s(name, sizeof(name) / sizeof(name[0]), L"Productivity");
            displayUnit = 101;
        }
        const wchar_t* unit = L"?";
        if (displayUnit == STATS_UNIT_MASS) unit = L"t/d";
        else if (displayUnit == STATS_UNIT_VOLUME) unit = L"m3/d";
        else if (displayUnit == STATS_UNIT_ELECTRIC) unit = L"MWh/d";
        else if (displayUnit == STATS_UNIT_HEAT) unit = L"GJ/d";
        else if (displayUnit == STATS_UNIT_COUNT) unit = L"u/d";
        else if (displayUnit == 100) unit = L"workers";
        else if (displayUnit == 101) unit = L"%";
        if (hasValue[i])
        {
            if (sourceName)
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, legendX, entryY,
                                   SeriesTextColor(factory, series), L"%ls %ls  %.2f %ls  peak %.2f",
                                   name, direction, latestReal[i], unit, legendScale[i]);
            else if (displayUnit == 100)
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, legendX, entryY,
                                   SeriesTextColor(factory, series), L"Workers  %.0f / %.0f",
                                   latestReal[i], legendScale[i]);
            else
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, legendX, entryY,
                                   SeriesTextColor(factory, series), L"Productivity  %.0f%%",
                                   latestReal[i]);
        }
        else
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, legendX, entryY,
                               SeriesTextColor(factory, series), L"%ls %ls - no data",
                                name, direction);
    }
}

static bool CopyActualSeries(const StatsRenderDailyFrame* frames, int count,
                             bool output, bool stock, int slot,
                             RenderDay* values, double scale, double* maximum,
                             double* latest)
{
    bool found = false;
    for (int day = 0; day < count; day++)
    {
        values[day].year = frames[day].year;
        values[day].day = frames[day].day;
        values[day].epochHash = frames[day].epochHash;
        const StatsRenderMetricValue* metrics = stock
            ? (output ? frames[day].stockOutputs : frames[day].stockInputs)
            : (output ? frames[day].acceptedOutputs : frames[day].acceptedInputs);
        int metricCount = stock
            ? (output ? frames[day].stockOutputCount : frames[day].stockInputCount)
            : (output ? frames[day].acceptedOutputCount : frames[day].acceptedInputCount);
        for (int metric = 0; metric < metricCount; metric++)
            if (metrics[metric].descriptorSlot == slot)
            {
                values[day].quantity = metrics[metric].quantity * scale;
                values[day].present = 1;
                values[day].observedDays = frames[day].observedDays ? metrics[metric].observedDays : 1;
                if (values[day].quantity > *maximum) *maximum = values[day].quantity;
                *latest = values[day].quantity;
                found = true;
                break;
            }
    }
    return found;
}

// The daily averages of one day, in the order in which each would stop the next from mattering:
// a full store or an empty bin halts the line however many people came to work.
int StatsFactoryDayLimit(const StatsRenderFactoryRef* factory, const StatsRenderDailyFrame* day,
                         unsigned* shortInputs, int missingWorkersPct)
{
    if (shortInputs) *shortInputs = 0;
    // Like lost power, a brief interruption (up to 5% of samples) doesn't
    // take the whole day. A specific waste warning beats generic full output.
    if (day->wasteFullPercent > 5.0f) return FACTORY_LIMIT_WASTE_FULL;
    for (int i = 0; i < day->stockOutputCount; ++i)
        if (day->stockOutputs[i].capacity > 0.0f &&
            day->stockOutputs[i].quantity >= day->stockOutputs[i].capacity * 0.95f)
            return FACTORY_LIMIT_OUTPUT_FULL;
    unsigned inputs = 0;
    for (int i = 0; i < day->stockInputCount; ++i)
    {
        int slot = day->stockInputs[i].descriptorSlot;
        if (slot >= factory->inputCount || slot >= STATS_RENDER_METRIC_CAPACITY ||
            factory->inputs[slot].unitKind == STATS_UNIT_ELECTRIC) continue;
        float need = factory->inputs[slot].nominalRate;
        if (!_finite(need) || need <= 0.0f) continue;
        float share = day->stockInputs[i].quantity / need;
        if (share < 0.1f) inputs |= 1u << slot; // of what a full workday uses
    }
    if (inputs)
    {
        if (shortInputs) *shortInputs = inputs;
        return FACTORY_LIMIT_INPUT_SHORT;
    }
    if (day->powerAvailability >= 0.0f && day->powerAvailability < 95.0f) return FACTORY_LIMIT_POWER;
    // workersNeeded is the sampled target after applying the manual slider.
    // Equality is not a shortage. Panel history retains its original 10% rule.
    if (day->workersNeeded > 0.0f && 100.0 * day->workers < (100 - missingWorkersPct) * (double)day->workersNeeded)
        return FACTORY_LIMIT_WORKERS;
    return day->factor < 0.005f ? FACTORY_LIMIT_IDLE : FACTORY_LIMIT_NONE;
}

struct FactoryLimitSummary
{
    int days;
    int limitDays[FACTORY_LIMIT_COUNT];
    int main;      // the FACTORY_LIMIT_* most days share; NONE only if it has the most
    // The input that was short on every INPUT_SHORT day, if there is one and only one. A line
    // that names a good may not count days on which only another one was missing.
    int inputSlot;
    int inputDays[STATS_RENDER_METRIC_CAPACITY]; // days each input was short
};

static FactoryLimitSummary SummariseFactoryLimits(const StatsRenderFactoryRef* factory,
                                                  const StatsRenderDailyFrame* frames, int count)
{
    FactoryLimitSummary summary = {};
    summary.inputSlot = -1;
    for (int i = 0; i < count; ++i)
    {
        const StatsRenderDailyFrame* frame = &frames[i];
        if (!frame->observedDays)
        {
            unsigned inputs = 0;
            ++summary.limitDays[StatsFactoryDayLimit(factory, frame, &inputs)];
            for (int slot = 0; slot < STATS_RENDER_METRIC_CAPACITY; ++slot)
                if (inputs & (1u << slot)) ++summary.inputDays[slot];
            ++summary.days;
            continue;
        }
        summary.days += frame->observedDays;
        for (int limit = 0; limit < FACTORY_LIMIT_COUNT; ++limit)
            summary.limitDays[limit] += frame->limitDays[limit];
        for (int slot = 0; slot < STATS_RENDER_METRIC_CAPACITY; ++slot)
            summary.inputDays[slot] += frame->inputShortDays[slot];
    }
    for (int limit = 1; limit < FACTORY_LIMIT_COUNT; ++limit)
        if (summary.limitDays[limit] > summary.limitDays[summary.main] ||
            (summary.main == FACTORY_LIMIT_NONE && summary.limitDays[limit] > 0 &&
             summary.limitDays[limit] == summary.limitDays[FACTORY_LIMIT_NONE]))
            summary.main = limit;
    int always = 0;
    for (int slot = 0; slot < factory->inputCount && slot < STATS_RENDER_METRIC_CAPACITY; ++slot)
        if (summary.inputDays[slot] > 0 &&
            summary.inputDays[slot] == summary.limitDays[FACTORY_LIMIT_INPUT_SHORT])
        {
            summary.inputSlot = slot;
            ++always;
        }
    if (always != 1) summary.inputSlot = -1;
    return summary;
}

// One line above the charts, over the same days as the charts. Returns the height it took.
static float DrawFactoryLimitLine(const StatsRenderFactoryRef* factory,
                                  const StatsRenderDailyFrame* frames, int count,
                                  void* font, float x, float y, float dpi)
{
    FactoryLimitSummary summary = SummariseFactoryLimits(factory, frames, count);
    if (summary.days <= 0) return 0.0f;
    wchar_t cause[96] = {}, line[192];
    if (summary.main == FACTORY_LIMIT_INPUT_SHORT)
    {
        wchar_t name[24] = {};
        if (summary.inputSlot >= 0)
            FriendlyResourceName(factory->inputs[summary.inputSlot].name, name,
                                 sizeof(name) / sizeof(name[0]));
        StatsFormat(cause, sizeof(cause) / sizeof(cause[0]),
                    name[0] ? STATS_TEXT_LIMIT_INPUT : STATS_TEXT_LIMIT_INPUTS, name);
    }
    else if (summary.main != FACTORY_LIMIT_NONE)
        wcscpy_s(cause, sizeof(cause) / sizeof(cause[0]), StatsText(
            summary.main == FACTORY_LIMIT_WASTE_FULL ? STATS_TEXT_LIMIT_WASTE
            : summary.main == FACTORY_LIMIT_OUTPUT_FULL ? STATS_TEXT_LIMIT_OUTPUT
            : summary.main == FACTORY_LIMIT_POWER ? STATS_TEXT_LIMIT_POWER
            : summary.main == FACTORY_LIMIT_WORKERS ? STATS_TEXT_LIMIT_WORKERS
            : STATS_TEXT_LIMIT_IDLE));
    if (cause[0])
        StatsFormat(line, sizeof(line) / sizeof(line[0]), STATS_TEXT_LIMIT_MAIN, cause,
                    TextNumber(summary.limitDays[summary.main]), TextNumber(summary.days));
    else
        StatsFormat(line, sizeof(line) / sizeof(line[0]), STATS_TEXT_LIMIT_NONE,
                    TextNumber(summary.limitDays[FACTORY_LIMIT_NONE]), TextNumber(summary.days));
    PrintText(font, x, y, cause[0] ? PANEL_LABEL_COLOUR : PANEL_DATA_COLOUR, line);
    TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_LIMIT, NULL,
                   x, y - dpi * 4.0f, x + dpi * 522.0f, y + dpi * 20.0f);
    wchar_t counts[320];
    StatsFormat(counts, sizeof(counts) / sizeof(counts[0]), STATS_TEXT_LIMIT_COUNTS,
                TextNumber(summary.limitDays[FACTORY_LIMIT_OUTPUT_FULL]),
                TextNumber(summary.limitDays[FACTORY_LIMIT_INPUT_SHORT]),
                TextNumber(summary.limitDays[FACTORY_LIMIT_POWER]),
                TextNumber(summary.limitDays[FACTORY_LIMIT_WORKERS]),
                TextNumber(summary.limitDays[FACTORY_LIMIT_IDLE]),
                TextNumber(summary.limitDays[FACTORY_LIMIT_NONE]));
    if (summary.limitDays[FACTORY_LIMIT_WASTE_FULL])
    {
        wchar_t waste[80];
        StatsFormat(waste, _countof(waste), STATS_TEXT_LIMIT_WASTE_COUNT,
                    TextNumber(summary.limitDays[FACTORY_LIMIT_WASTE_FULL]));
        wcsncat_s(counts, _countof(counts), L" ", _TRUNCATE);
        wcsncat_s(counts, _countof(counts), waste, _TRUNCATE);
    }
    // Several inputs: how often each. More than one can be short on the same day.
    wchar_t goods[160] = {};
    int listed = 0;
    for (int slot = 0; slot < factory->inputCount && slot < STATS_RENDER_METRIC_CAPACITY; ++slot)
    {
        if (summary.inputDays[slot] <= 0) continue;
        wchar_t name[24] = {}, part[64];
        FriendlyResourceName(factory->inputs[slot].name, name, sizeof(name) / sizeof(name[0]));
        swprintf_s(part, sizeof(part) / sizeof(part[0]), L"%ls%ls %d", listed ? L", " : L"", name,
                   summary.inputDays[slot]);
        if (wcslen(goods) + wcslen(part) >= sizeof(goods) / sizeof(goods[0])) break;
        wcscat_s(goods, sizeof(goods) / sizeof(goods[0]), part);
        ++listed;
    }
    size_t used = wcslen(counts);
    if (listed > 1 && used + 2 < sizeof(counts) / sizeof(counts[0]))
    {
        counts[used++] = L' ';
        StatsFormat(counts + used, sizeof(counts) / sizeof(counts[0]) - used,
                    STATS_TEXT_LIMIT_BY_INPUT, goods);
    }
    TooltipNote(TT_FACTORY_LIMIT, counts);
    return dpi * 28.0f;
}

static int FrameDays(const StatsRenderDailyFrame* frame)
{
    return frame->observedDays ? frame->observedDays : 1;
}

// Recipe water has supply and quality observations, not a normal stock
// series. Don't reserve a stock lane for it, even before the first reading.
static bool FactoryStockInput(const StatsRenderSeriesDescriptor& input)
{
    return input.unitKind != STATS_UNIT_ELECTRIC && _stricmp(input.name, "water") != 0;
}

static float FactoryChartBaseHeight(int detailRows, int outputLanes, int inputLanes,
                                    bool stock)
{
    if (!stock) return 400.0f + 20.0f * (float)detailRows;
    float height = 399.0f + 20.0f * (float)detailRows;
    height += outputLanes > 0 ? 48.0f + 82.0f * (float)outputLanes : 72.0f;
    height += inputLanes > 0 ? 48.0f + 82.0f * (float)inputLanes : 80.0f;
    return height;
}

static float DrawActualFactoryHistory(const StatsRenderFactoryRef* factory,
                                      const StatsRenderDailyFrame* frames, int count,
                                      void* font, float x, float y, float dpi,
                                      float maximumHeight)
{
    const float plotX = x;
    const float plotWidth = dpi * 522.0f;
    void* axisFont = AxisFontOr(font);
    int maximumDetails = factory->outputCount > factory->inputCount
        ? factory->outputCount : factory->inputCount;
    if (maximumDetails > 5) maximumDetails = 5;
    int outputLaneLimit = factory->outputCount < 2 ? factory->outputCount : 2;
    int eligibleInputs = 0;
    for (int input = 0; input < factory->inputCount; ++input)
        if (FactoryStockInput(factory->inputs[input])) ++eligibleInputs;
    int inputLaneLimit = eligibleInputs < 3 ? eligibleInputs : 3;
    bool drawStock = g_statsRuntimeFeatures.stock &&
                     (outputLaneLimit > 0 || inputLaneLimit > 0);
    float availableBaseHeight = dpi > 0.0f ? maximumHeight / dpi : 0.0f;
    if (drawStock)
    {
        int maximumOutputLanes = outputLaneLimit;
        int maximumInputLanes = inputLaneLimit;
        int bestOutputLanes = 0;
        int bestInputLanes = 0;
        int bestTotal = 0;
        for (int outputs = 0; outputs <= maximumOutputLanes; ++outputs)
            for (int inputs = 0; inputs <= maximumInputLanes; ++inputs)
            {
                int total = outputs + inputs;
                if (!total || FactoryChartBaseHeight(0, outputs, inputs, true) >
                              availableBaseHeight) continue;
                bool balanced = outputs > 0 && inputs > 0;
                bool bestBalanced = bestOutputLanes > 0 && bestInputLanes > 0;
                if (total > bestTotal || (total == bestTotal && balanced && !bestBalanced))
                {
                    bestOutputLanes = outputs;
                    bestInputLanes = inputs;
                    bestTotal = total;
                }
            }
        outputLaneLimit = bestOutputLanes;
        inputLaneLimit = bestInputLanes;
        drawStock = bestTotal > 0;
    }
    int detailLimit = 0;
    while (detailLimit < maximumDetails &&
           FactoryChartBaseHeight(detailLimit + 1, outputLaneLimit, inputLaneLimit,
                                  drawStock) <= availableBaseHeight)
        ++detailLimit;

    memset(g_throughputScratch, 0, sizeof(g_throughputScratch));
    RenderDay (*throughput)[STATS_RENDER_FULL_DAYS] = g_throughputScratch;
    int throughputSeries[6] = {};
    double throughputLatest[6] = {};
    double throughputLatestRaw[6] = {};
    double throughputMaximum = 100.0;
    int throughputCount = 0;

    for (int output = 0; g_statsRuntimeFeatures.acceptedFlow &&
         g_statsRuntimeFeatures.honestDenom &&
         output < factory->outputCount && throughputCount < 6; output++)
    {
        double nominal = factory->outputs[output].nominalRate;
        if (nominal <= 0.0) continue;
        double latest = 0.0;
        if (CopyActualSeries(frames, count, true, false, output,
                             throughput[throughputCount], 100.0 / nominal,
                             &throughputMaximum, &latest))
        {
            throughputSeries[throughputCount] = output;
            throughputLatest[throughputCount] = latest;
            throughputLatestRaw[throughputCount++] = latest * nominal / 100.0;
        }
    }
    for (int input = 0; g_statsRuntimeFeatures.acceptedFlow &&
         g_statsRuntimeFeatures.honestDenom &&
         input < factory->inputCount && throughputCount < 6; input++)
    {
        double nominal = factory->inputs[input].nominalRate;
        if (nominal <= 0.0) continue;
        double latest = 0.0;
        if (CopyActualSeries(frames, count, false, false, input,
                             throughput[throughputCount], 100.0 / nominal,
                             &throughputMaximum, &latest))
        {
            throughputSeries[throughputCount] = factory->outputCount + input;
            throughputLatest[throughputCount] = latest;
            throughputLatestRaw[throughputCount++] = latest * nominal / 100.0;
        }
    }
    for (int series = 0; series < throughputCount; series++)
        for (int day = 0; day < count; day++)
            if (throughput[series][day].present && throughput[series][day].quantity > 100.0)
                throughput[series][day].quantity = 100.0;
    throughputMaximum = 100.0;
    PanelHeading(font, x, y, dpi * 522, dpi * 25, dpi, L"Production  |  capacity 0-100%");
    float laneY = y + dpi * 28.0f;
    float graphY = laneY + dpi * 22.0f;
    float laneHeight = dpi * 35.0f;
    // Hover: the "Production" title row and the throughput lane it introduces.
    TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_THROUGHPUT, NULL,
                   x, y - dpi * 4.0f, plotX + plotWidth, graphY + laneHeight);
    if (throughputCount > 0)
        TooltipHitPoint(throughput[0], count, plotX, graphY, plotWidth, laneHeight, dpi, L"%", 0);
    if (throughputCount > 0)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                           SeriesTextColor(factory, throughputSeries[0]),
                           L"Factory throughput  %.0f%%", throughputLatest[0]);
    else
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                           PANEL_AXIS_COLOUR, L"%ls", L"Factory throughput - no data");
    DrawGraphRule(plotX, plotX + plotWidth, graphY, dpi);
    DrawGraphRule(plotX, plotX + plotWidth, graphY + laneHeight * 0.5f, dpi);
    DrawGraphRule(plotX, plotX + plotWidth, graphY + laneHeight, dpi);
    bool drewThroughput = false;
    if (throughputCount > 0)
    {
        C3DColor color = SeriesColor(factory, throughputSeries[0]);
        drewThroughput = DrawGraphSegments(throughput[0], count, plotX, graphY,
                                            plotWidth, laneHeight, dpi, 0.0,
                                            throughputMaximum, &color, 2.0f, false, 0.0f);
    }
    DrawTimeAxis(frames, count, axisFont, plotX, graphY + laneHeight,
                 plotWidth, dpi, true);
    float throughputBottom = graphY + laneHeight + dpi * 26.0f;
    int outputDetails = factory->outputCount < detailLimit
        ? factory->outputCount : detailLimit;
    int inputDetails = factory->inputCount < detailLimit
        ? factory->inputCount : detailLimit;
    const int hidden[] = { factory->outputCount - detailLimit, factory->inputCount - detailLimit };
    for (int direction = 0; direction < 2; direction++)
    {
        wchar_t heading[48];
        const wchar_t* label = direction == 0 ? L"OUTPUT" : L"INPUTS";
        if (hidden[direction] > 0)
            swprintf_s(heading, _countof(heading), L"%ls (+%d)", label, hidden[direction]);
        PanelHeading(font, x + dpi * 270 * direction, throughputBottom + dpi * 3, dpi * 252, dpi * 20, dpi,
                     hidden[direction] > 0 ? heading : label);
        int descriptorCount = direction == 0 ? factory->outputCount : factory->inputCount;
        int visibleDescriptors = direction == 0 ? outputDetails : inputDetails;
        for (int slot = 0; slot < descriptorCount && slot < visibleDescriptors; slot++)
        {
            bool output = direction == 0;
            int encoded = output ? slot : factory->outputCount + slot;
            const StatsRenderSeriesDescriptor* descriptor = output
                ? &factory->outputs[slot] : &factory->inputs[slot];
            int valueIndex = -1;
            for (int series = 0; series < throughputCount; series++)
                if (throughputSeries[series] == encoded) { valueIndex = series; break; }
            wchar_t name[24] = {};
            FriendlyResourceName(descriptor->name, name, sizeof(name) / sizeof(name[0]));
            float detailX = x + (output ? 0.0f : dpi * 270.0f);
            float detailY = throughputBottom + dpi * (24.0f + 20.0f * (float)slot);
            // Hover: one accepted-flow row (produced / used) per resource.
            TooltipHitTest(TT_DOMAIN_FACTORY,
                           output ? TT_FACTORY_OUTPUT_ROW : TT_FACTORY_INPUT_ROW, name,
                           detailX, detailY - dpi * 3.0f,
                           detailX + dpi * 255.0f, detailY + dpi * 17.0f);
            if (valueIndex >= 0)
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, detailX, detailY,
                                   SeriesTextColor(factory, encoded), L"%ls %ls %.2f %ls",
                                   name, output ? L"produced" : L"used",
                                   throughputLatestRaw[valueIndex],
                                   DailyFlowUnit(descriptor->unitKind));
            else
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, detailX, detailY,
                                   PANEL_AXIS_COLOUR, L"%ls %ls - no data", name,
                                   output ? L"produced" : L"used");
        }
    }
    int detailRows = outputDetails > inputDetails ? outputDetails : inputDetails;
    throughputBottom += dpi * (28.0f + 20.0f * (float)detailRows);
    if (!drewThroughput)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, plotX,
                            graphY + dpi * 9.0f,
                            PANEL_DATA_COLOUR, L"%ls", L"Collecting accepted transactions...");

    const float operationsTitleY = throughputBottom + dpi * 28.0f;
    DrawSectionRule(x, operationsTitleY - dpi * 12.0f, dpi * 522.0f, dpi);
    PanelHeading(font, x, operationsTitleY, dpi * 522, dpi * 25, dpi, L"Operations  |  shared 0-100% scale");
    memset(g_operationsScratch, 0, sizeof(g_operationsScratch));
    RenderDay (*operations)[STATS_RENDER_FULL_DAYS] = g_operationsScratch;
    double operationLatest[2] = {};
    for (int day = 0; day < count; day++)
    {
        for (int series = 0; series < 2; series++)
        {
            operations[series][day].year = frames[day].year;
            operations[series][day].day = frames[day].day;
            operations[series][day].epochHash = frames[day].epochHash;
        }
        if (_finite(frames[day].workers) && _finite(frames[day].workersNeeded) &&
            frames[day].workers >= 0.0f && frames[day].workersNeeded > 0.0f)
        {
            double utilization = frames[day].workers * 100.0 / frames[day].workersNeeded;
            operationLatest[0] = utilization;
            operations[0][day].quantity = utilization > 100.0 ? 100.0 : utilization;
            operations[0][day].present = 1;
            operations[0][day].observedDays = FrameDays(&frames[day]);
        }
        if (_finite(frames[day].factor) && frames[day].factor >= 0.0f)
        {
            double productivity = frames[day].factor * 100.0;
            operationLatest[1] = productivity;
            operations[1][day].quantity = productivity > 100.0 ? 100.0 : productivity;
            operations[1][day].present = 1;
            operations[1][day].observedDays = FrameDays(&frames[day]);
        }
    }
    const StatsRenderDailyFrame* latestFrame = count > 0 ? &frames[count - 1] : NULL;
    int workersSeries = factory->outputCount + factory->inputCount;
    for (int series = 0; series < 2; series++)
    {
        float laneY = operationsTitleY + dpi * (28.0f + 82.0f * (float)series);
        float operationGraphY = laneY + dpi * 22.0f;
        float laneHeight = dpi * 35.0f;
        // Hover: the Workers lane (series 0) and the Productivity lane (series 1).
        TooltipHitTest(TT_DOMAIN_FACTORY,
                       series == 0 ? TT_FACTORY_WORKERS : TT_FACTORY_PRODUCTIVITY, NULL,
                       x, laneY - dpi * 4.0f, plotX + plotWidth,
                       operationGraphY + laneHeight);
        TooltipHitPoint(operations[series], count, plotX, operationGraphY, plotWidth, laneHeight,
                        dpi, L"%", 0);
        if (series == 0)
        {
            if (latestFrame && latestFrame->workersNeeded > 0.0f)
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                                   SeriesTextColor(factory, workersSeries),
                                   L"Workers  %.0f / %.0f  %.0f%%", latestFrame->workers,
                                   latestFrame->workersNeeded, operationLatest[0]);
            else
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                                   PANEL_AXIS_COLOUR, L"%ls",
                                   L"Workers - no data in selected period");
        }
        else
        {
            if (latestFrame)
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                                   SeriesTextColor(factory, workersSeries + 1),
                                   L"Productivity  %.0f%%", operationLatest[1]);
            else
                g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                                   PANEL_AXIS_COLOUR, L"%ls",
                                   L"Productivity - no data in selected period");
        }
        DrawGraphRule(plotX, plotX + plotWidth, operationGraphY, dpi);
        DrawGraphRule(plotX, plotX + plotWidth, operationGraphY + laneHeight * 0.5f, dpi);
        DrawGraphRule(plotX, plotX + plotWidth, operationGraphY + laneHeight, dpi);
        C3DColor color = SeriesColor(factory, workersSeries + series);
        DrawGraphSegments(operations[series], count, plotX, operationGraphY, plotWidth,
                           laneHeight, dpi, 0.0, 100.0, &color, 2.0f, false, 0.0f);
        DrawTimeAxis(frames, count, axisFont, plotX, operationGraphY + laneHeight,
                     plotWidth, dpi, series == 1);
    }
    // Hover: the power-supply summary line drawn below the two Operations lanes.
    TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_POWER, NULL,
                   x, operationsTitleY + dpi * 200.0f,
                   x + dpi * 420.0f, operationsTitleY + dpi * 222.0f);
    int powerInterruptedDays = 0;
    int powerObservedDays = 0;
    double worstPowerAvailability = 100.0;
    for (int day = 0; day < count; day++)
        if (frames[day].powerAvailability >= 0.0f)
        {
            powerObservedDays++;
            if (frames[day].powerAvailability < 99.999f)
            {
                powerInterruptedDays++;
                if (frames[day].powerAvailability < worstPowerAvailability)
                    worstPowerAvailability = frames[day].powerAvailability;
            }
        }
    if (powerInterruptedDays > 0)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x,
                            operationsTitleY + dpi * 204.0f, PANEL_LABEL_COLOUR,
                            L"Power interruptions  %d day(s) | worst %.0f%% available",
                           powerInterruptedDays, worstPowerAvailability);
    else if (powerObservedDays > 0)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x,
                            operationsTitleY + dpi * 204.0f, PANEL_AXIS_COLOUR,
                            L"%ls", L"Power supply: stable in selected period");
    else
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x,
                            operationsTitleY + dpi * 204.0f, PANEL_AXIS_COLOUR,
                            L"%ls", L"Power availability unavailable for selected period");

    if (!drawStock) return operationsTitleY - y + dpi * 233.0f;

    const float outputStockTitleY = operationsTitleY + dpi * 232.0f;
    DrawSectionRule(x, outputStockTitleY - dpi * 12.0f, dpi * 522.0f, dpi);
    // Draw the heading once, after the lanes have supplied the near-full warning.
    int outputStockLane = 0;
    bool anyOutputNearFull = false;
    for (int output = 0; output < factory->outputCount &&
         outputStockLane < outputLaneLimit; output++)
    {
        memset(g_stockValueScratch, 0, sizeof(g_stockValueScratch));
        memset(g_stockWarningScratch, 0, sizeof(g_stockWarningScratch));
        RenderDay* values = g_stockValueScratch;
        RenderDay* warningValues = g_stockWarningScratch;
        double maximum = 0.0;
        double latest = 0.0;
        bool hasData = CopyActualSeries(frames, count, true, true, output, values, 1.0,
                                        &maximum, &latest);
        double graphMaximum = maximum > 0.0 ? maximum * 1.05 : maximum;
        double latestCapacity = 0.0;
        bool nearFull = false;
        for (int day = 0; day < count; day++)
        {
            warningValues[day].year = frames[day].year;
            warningValues[day].day = frames[day].day;
            warningValues[day].epochHash = frames[day].epochHash;
            for (int metric = 0; metric < frames[day].stockOutputCount; metric++)
                if (frames[day].stockOutputs[metric].descriptorSlot == output)
                {
                    double capacity = frames[day].stockOutputs[metric].capacity;
                    latestCapacity = capacity;
                    if (capacity > 0.0 &&
                        frames[day].stockOutputs[metric].quantity / capacity >= 0.95)
                    {
                        nearFull = true;
                        warningValues[day].quantity = values[day].quantity;
                        warningValues[day].present = values[day].present;
                    }
                    break;
                }
        }
        anyOutputNearFull = anyOutputNearFull || nearFull;
        float laneY = outputStockTitleY + dpi * (28.0f + 82.0f * (float)outputStockLane);
        float graphY = laneY + dpi * 22.0f;
        float laneHeight = dpi * 35.0f;
        wchar_t name[24] = {};
        FriendlyResourceName(factory->outputs[output].name, name,
                             sizeof(name) / sizeof(name[0]));
        const wchar_t* unit = StockUnit(factory->outputs[output].unitKind);
        // Hover: one finished-goods on-site stock lane per output resource.
        TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_STOCK_OUT, name,
                       x, laneY - dpi * 4.0f, x + dpi * 522.0f, graphY + laneHeight);
        if (hasData)
            TooltipHitPoint(values, count, x, graphY, dpi * 522.0f, laneHeight, dpi, unit, 2);
        if (!hasData)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                               PANEL_AXIS_COLOUR, L"%ls - no data in selected period", name);
        else if (latestCapacity > 0.0)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                               nearFull ? PANEL_LABEL_COLOUR : SeriesTextColor(factory, output),
                               L"%ls  %.2f %ls | range 0-%.2f of %.2f %ls",
                               name, latest, unit, maximum, latestCapacity, unit);
        else
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                               SeriesTextColor(factory, output),
                               L"%ls  %.2f %ls | range 0-%.2f %ls | capacity unavailable",
                               name, latest, unit, maximum, unit);
        C3DColor color = SeriesColor(factory, output);
        DrawGraphRule(x, x + dpi * 522.0f, graphY, dpi);
        DrawGraphRule(x, x + dpi * 522.0f, graphY + laneHeight, dpi);
        if (hasData)
            DrawGraphSegments(values, count, x, graphY, dpi * 522.0f, laneHeight, dpi,
                              0.0, graphMaximum, &color, 2.0f, false, 0.0f);
        if (nearFull)
        {
            const C3DColor warningColor = { 0.78f, 0.02f, 0.015f, 1.0f };
            DrawGraphSegments(warningValues, count, x, graphY, dpi * 522.0f,
                              laneHeight, dpi, 0.0, graphMaximum, &warningColor,
                               3.5f, false, 0.0f);
        }
        DrawTimeAxis(frames, count, axisFont, x, graphY + laneHeight,
                     dpi * 522.0f, dpi,
                     outputStockLane + 1 == outputLaneLimit && inputLaneLimit == 0);
        outputStockLane++;
    }
    PanelHeading(font, x, outputStockTitleY, dpi * 522, dpi * 25, dpi,
                 anyOutputNearFull ? L"Storage  |  Output near full - production may be limited" :
                 outputLaneLimit > 0 ? L"Storage  |  OUTPUT  |  scale per row" :
                                       L"Storage - hidden at current UI scale");
    const float stockTitleY = outputStockTitleY +
        dpi * (outputStockLane > 0 ? 48.0f + 82.0f * (float)outputStockLane : 72.0f);
    if (!eligibleInputs) return stockTitleY - y;
    PanelHeading(font, x, stockTitleY, dpi * 522, dpi * 25, dpi,
                 inputLaneLimit > 0 ? L"INPUT  |  scale shown per row" : L"INPUT - hidden at current UI scale");
    int stockLane = 0;
    for (int input = 0; input < factory->inputCount && stockLane < inputLaneLimit; input++)
    {
        if (!FactoryStockInput(factory->inputs[input])) continue;
        memset(g_stockValueScratch, 0, sizeof(g_stockValueScratch));
        RenderDay* values = g_stockValueScratch;
        double maximum = 0.0;
        double latest = 0.0;
        bool hasData = CopyActualSeries(frames, count, false, true, input, values, 1.0,
                                        &maximum, &latest);
        double graphMaximum = maximum > 0.0 ? maximum * 1.05 : maximum;
        float laneY = stockTitleY + dpi * (28.0f + 82.0f * (float)stockLane);
        float graphY = laneY + dpi * 22.0f;
        float laneHeight = dpi * 35.0f;
        wchar_t name[24] = {};
        FriendlyResourceName(factory->inputs[input].name, name,
                             sizeof(name) / sizeof(name[0]));
        const wchar_t* unit = StockUnit(factory->inputs[input].unitKind);
        // Hover: one available input stock lane per (non-electric) input resource.
        TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_STOCK_IN, name,
                       x, laneY - dpi * 4.0f, x + dpi * 522.0f, graphY + laneHeight);
        if (hasData)
            TooltipHitPoint(values, count, x, graphY, dpi * 522.0f, laneHeight, dpi, unit, 2);
        if (hasData)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                               SeriesTextColor(factory, factory->outputCount + input),
                               L"%ls  %.2f %ls | range 0-%.2f %ls",
                               name, latest, unit, maximum, unit);
        else
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneY,
                               PANEL_AXIS_COLOUR, L"%ls - no data in selected period", name);
        C3DColor color = SeriesColor(factory, factory->outputCount + input);
        DrawGraphRule(x, x + dpi * 522.0f, graphY, dpi);
        DrawGraphRule(x, x + dpi * 522.0f, graphY + laneHeight, dpi);
        if (hasData)
            DrawGraphSegments(values, count, x, graphY, dpi * 522.0f, laneHeight, dpi,
                              0.0, graphMaximum, &color, 2.0f, false, 0.0f);
        DrawTimeAxis(frames, count, axisFont, x, graphY + laneHeight,
                     dpi * 522.0f, dpi, stockLane + 1 == inputLaneLimit);
        stockLane++;
    }
    return stockTitleY - y +
        dpi * (stockLane > 0 ? 48.0f + 82.0f * (float)stockLane : 80.0f);
}

static bool SafeDrawExpandControl(void* game, void* window, float x, float y,
                                  bool collapsed)
{
    if (InterlockedCompareExchange(&g_interactionEnabled, 0, 0) <= 0) return collapsed;
    bool result = collapsed;
    __try
    {
        result = g_drawExpandControl(game, window, x, y, collapsed, 30.0f);
    }
    __except (g_host->faultFilter("stats full-chart interaction", GetExceptionInformation()))
    {
        g_host->log("stats M3 full-chart interaction disabled after a fault");
        InterlockedExchange(&g_interactionEnabled, -1);
    }
    return result;
}

// Align the native 30px control with the chart gutter, never the translated
// text's left edge. Nested station sections keep their own chart indent.
static float PanelExpanderX(float chartX, float dpi)
{
    return chartX - dpi * 20.0f;
}

static int MonthFromDayOfYear(int dayOfYear, int* monthStart, int* monthEnd)
{
    static const int daysPerMonth[12] = { 31, 28, 31, 30, 31, 30,
                                          31, 31, 30, 31, 30, 31 };
    int start = 0;
    for (int month = 0; month < 12; month++)
    {
        int end = start + daysPerMonth[month] - 1;
        if (dayOfYear <= end)
        {
            if (monthStart) *monthStart = start;
            if (monthEnd) *monthEnd = end;
            return month;
        }
        start = end + 1;
    }
    if (monthStart) *monthStart = 334;
    if (monthEnd) *monthEnd = 364;
    return 11;
}

static void FormatOrdinalDate(long long ordinal, wchar_t* text, size_t capacity)
{
    static const int daysPerMonth[12] = { 31, 28, 31, 30, 31, 30,
                                          31, 31, 30, 31, 30, 31 };
    int year = (int)(ordinal / 365);
    int dayOfYear = (int)(ordinal % 365);
    if (dayOfYear < 0)
    {
        dayOfYear += 365;
        year--;
    }
    int month = 0;
    while (month < 11 && dayOfYear >= daysPerMonth[month])
    {
        dayOfYear -= daysPerMonth[month];
        month++;
    }
    swprintf_s(text, capacity, L"%d. %ls %d", dayOfYear + 1,
               StatsText((StatsTextId)(STATS_TEXT_MONTH_1 + month)), year);
}

// Kept for the compact form only; the axis itself now formats through
// time_axis_format.h, which picks the granularity from the span being drawn.
static void FormatCompactOrdinalDate(long long ordinal, wchar_t* text, size_t capacity)
{
    TimeAxisFormatLabel(ordinal, TIME_AXIS_DAY_MONTH, text, capacity);
}

// The x-axis. Label granularity is a function of the SPAN, not a constant: with
// binning shipped, a 2.7-year range drew "21 Jun / 15 Jan / 12 Aug / 9 Mar" -
// three different years on screen and no label saying which. See
// time_axis_format.h for the thresholds and the reasoning.
static void DrawTimeAxis(const StatsRenderDailyFrame* frames, int count, void* font,
                         float x, float y, float width, float dpi, bool labels)
{
    if (!frames || count <= 0 || !font) return;
    long long firstOrdinal = (long long)frames[0].year * 365 + frames[0].day;
    long long lastOrdinal = (long long)frames[count - 1].year * 365 +
                            frames[count - 1].day;
    long long span = lastOrdinal - firstOrdinal;
    if (span < 0) span = 0;

    int granularity = TimeAxisResolveGranularity(span, width, dpi);
    int tickCount = TimeAxisTicksThatFit(granularity, width, dpi);
    float labelWidth = TimeAxisLabelWidth(granularity, dpi);
    int divisor = tickCount - 1;
    if (divisor < 1) divisor = 1;

    for (int tick = 0; tick < tickCount; ++tick)
    {
        float fraction = (float)tick / (float)divisor;
        float tickX = x + width * fraction;
        long long ordinal = firstOrdinal + (lastOrdinal - firstOrdinal) * tick / divisor;
        wchar_t label[16] = {};
        TimeAxisFormatLabel(ordinal, granularity, label,
                            sizeof(label) / sizeof(label[0]));
        DrawGraphTick(tickX, y, dpi);
        if (!labels) continue;
        float labelX = tickX - TimeAxisLabelOffset(tick, tickCount, labelWidth);
        // The offsets are computed from an ESTIMATED label width (no text
        // measurement is available here), so clamp to the axis as a backstop:
        // a label that starts left of the plot or runs past its right edge
        // would collide with the neighbouring lane's furniture.
        if (labelX < x) labelX = x;
        if (labelX + labelWidth > x + width) labelX = x + width - labelWidth;
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, labelX,
                           y + dpi * 6.0f, PANEL_DATE_COLOUR, L"%ls", label);
    }
}

static long long ShiftOrdinalDate(long long ordinal, int monthDelta, int yearDelta)
{
    static const int daysPerMonth[12] = { 31, 28, 31, 30, 31, 30,
                                          31, 31, 30, 31, 30, 31 };
    int year = (int)(ordinal / 365);
    int dayOfYear = (int)(ordinal % 365);
    int month = 0;
    int dayOfMonth = dayOfYear;
    while (month < 11 && dayOfMonth >= daysPerMonth[month])
    {
        dayOfMonth -= daysPerMonth[month];
        month++;
    }
    month += monthDelta;
    while (month < 0) { month += 12; year--; }
    while (month >= 12) { month -= 12; year++; }
    year += yearDelta;
    if (dayOfMonth >= daysPerMonth[month]) dayOfMonth = daysPerMonth[month] - 1;
    int shiftedDay = dayOfMonth;
    for (int i = 0; i < month; i++) shiftedDay += daysPerMonth[i];
    return (long long)year * 365 + shiftedDay;
}

static bool DrawMomentaryControl(void* game, void* window, float x, float y,
                                 bool plus)
{
    bool initialCollapsed = plus;
    return SafeDrawExpandControl(game, window, x, y, initialCollapsed) != initialCollapsed;
}

static __declspec(noinline) void* ProbeAxisFont(void* fallback)
{
    if (!StatsSampleRange(g_exeBase + P_AXIS_FONT, sizeof(void*))) return fallback;
    void* compactFont = *(void**)(g_exeBase + P_AXIS_FONT);
    if (!compactFont || compactFont == fallback || !StatsSampleRange(compactFont, sizeof(void*)) ||
        !DrawResourceReady(*(void**)compactFont))
        return fallback;
    return compactFont;
}

static __declspec(noinline) void* AxisFontOr(void* fallback)
{
    __try { return ProbeAxisFont(fallback); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return fallback; }
}

static void ComputeDateBounds(const ChartInteractionState* state,
                               long long first, long long latest,
                               long long* start, long long* end)
{
    int latestYear = (int)(latest / 365);
    int latestDay = (int)(latest % 365);
    *start = first;
    *end = latest;
    int monthStart = 0;
    int monthEnd = 364;
    int month = MonthFromDayOfYear(latestDay, &monthStart, &monthEnd);
    if (state->datePreset == 0)
    {
        *start = (long long)latestYear * 365 + monthStart;
        *end = (long long)latestYear * 365 + monthEnd;
    }
    else if (state->datePreset == 1)
    {
        if (month == 0)
        {
            *start = (long long)(latestYear - 1) * 365 + 334;
            *end = (long long)(latestYear - 1) * 365 + 364;
        }
        else
        {
            int previousStart = 0;
            int previousEnd = 0;
            MonthFromDayOfYear(monthStart - 1, &previousStart, &previousEnd);
            *start = (long long)latestYear * 365 + previousStart;
            *end = (long long)latestYear * 365 + previousEnd;
        }
    }
    else if (state->datePreset == 2)
    {
        *start = (long long)latestYear * 365;
        *end = *start + 364;
    }
    else if (state->datePreset == 3)
    {
        *start = (long long)(latestYear - 1) * 365;
        *end = *start + 364;
    }
    else if (state->datePreset == 4)
    {
        *start = state->customStartOrdinal;
        *end = state->customEndOrdinal;
    }
    // CHART_DEFAULT_DATE_PRESET: the TRAILING twelve months, and the default for
    // every newly-allocated panel state.
    //
    // It is not "This year" (preset 2). That one is calendar-year-to-date, so
    // opening a panel in March asks for about 65 days - which on a binned lane
    // is four buckets, worse than either of the things this is choosing between.
    // A trailing window is the same size whenever it is opened.
    //
    // It reads state but does not WRITE any, deliberately. Resolving the default
    // by seeding a Custom range would have to happen inside the date controls,
    // which are not drawn when the feature is off or when a cramped station
    // panel has no room for them - and an unresolved Custom range is
    // start = end = 0, i.e. a chart filtered down to nothing. A preset that is
    // pure arithmetic over the bounds it is handed cannot fail that way.
    else if (state->datePreset == CHART_DEFAULT_DATE_PRESET)
    {
        *end = latest;
        *start = latest - 364;
        if (*start < first) *start = first;
    }
}

static float DrawDateRangeControls(void* game, void* window,
                                    ChartInteractionState* state,
                                    const StatsRenderDailyFrame* frames, int count,
                                    long long durableStart, long long durableEnd,
                                    void* font, float x, float y, float dpi)
{
    static const wchar_t* labels[6] = {
        L"This month", L"Last month", L"This year",
        L"Last year", L"Custom", L"All"
    };
    static const float widths[6] = { 94.0f, 96.0f, 86.0f, 86.0f, 78.0f, 50.0f };
    if (count <= 0 && (durableStart < 0 || durableEnd < durableStart))
        return dpi * 30.0f;
    long long first = durableStart >= 0 ? durableStart
        : (long long)frames[0].year * 365 + frames[0].day;
    long long last = durableEnd >= first ? durableEnd
        : (long long)frames[count - 1].year * 365 + frames[count - 1].day;
    if (!state->customStartOrdinal && !state->customEndOrdinal)
    {
        state->customStartOrdinal = first;
        state->customEndOrdinal = last;
    }
    if (state->customStartOrdinal < first) state->customStartOrdinal = first;
    if (state->customStartOrdinal > last) state->customStartOrdinal = last;
    if (state->customEndOrdinal < first) state->customEndOrdinal = first;
    if (state->customEndOrdinal > last) state->customEndOrdinal = last;

    float tabX = x;
    for (int preset = 0; preset < 6; preset++)
    {
        bool selected = state->datePreset == preset;
        float tabWidth = dpi * widths[preset];
        float visualWidth = tabWidth - dpi * 3.0f;
        bool requested = false;
        float lastHitX = -dpi * 30.0f;
        for (float hitX = dpi * 15.0f; hitX <= visualWidth - dpi * 15.0f;
             hitX += dpi * 30.0f)
        {
            bool collapsed = SafeDrawExpandControl(game, window, tabX + hitX,
                                                   y + dpi * 13.0f, !selected);
            if (!selected && !collapsed) requested = true;
            lastHitX = hitX;
        }
        float trailingHitX = visualWidth - dpi * 15.0f;
        if (trailingHitX - lastHitX > dpi * 5.0f)
        {
            bool collapsed = SafeDrawExpandControl(game, window, tabX + trailingHitX,
                                                   y + dpi * 13.0f, !selected);
            if (!selected && !collapsed) requested = true;
        }
        if (requested)
        {
            state->datePreset = preset;
            if (preset == 4)
            {
                state->customStartOrdinal = first;
                state->customEndOrdinal = last;
            }
            g_host->log("stats M3 date preset factory=%d preset=%d",
                        state->logicalId, preset);
        }
        DrawControlFill(tabX, y, visualWidth, dpi * 27.0f, dpi, selected);
        DrawControlOutline(tabX, y, visualWidth, dpi * 27.0f, dpi, selected);
        PanelLabel(font, tabX, y, visualWidth, dpi * 27.0f, dpi,
                   selected ? kChartControlTheme.selectedText : kChartControlTheme.text, labels[preset]);
        tabX += tabWidth;
    }

    long long displayStart = first;
    long long displayEnd = last;
    ComputeDateBounds(state, first, last, &displayStart, &displayEnd);
    const float fieldY = y + dpi * 54.0f;
    const float stepY = y + dpi * 112.0f;
    const float endX = x + dpi * 270.0f;
    for (int field = 0; field < 2; ++field)
    {
        const float left = field ? endX : x;
        PanelLabel(font, left, y + dpi * 30.0f, dpi * 245.0f, dpi * 24.0f, dpi, PANEL_DATA_COLOUR,
                   field ? L"End date:" : L"Start date:");
        DrawControlFill(left, fieldY, dpi * 245.0f, dpi * 28.0f, dpi, false);
        DrawControlOutline(left, fieldY, dpi * 245.0f, dpi * 28.0f, dpi, false);
        PanelLabel(font, left, y + dpi * 84.0f, dpi * 245.0f, dpi * 24.0f, dpi, PANEL_AXIS_COLOUR,
                   field ? L"Adjust end" : L"Adjust start");
    }

    struct StepCommand { float xOffset; bool plus; int monthDelta; int yearDelta; };
    static const StepCommand commands[8] = {
        { 0.0f, false, -1, 0 }, { 105.0f, true, 1, 0 },
        { 135.0f, false, 0, -1 }, { 230.0f, true, 0, 1 },
        { 270.0f, false, -1, 0 }, { 375.0f, true, 1, 0 },
        { 405.0f, false, 0, -1 }, { 500.0f, true, 0, 1 }
    };
    for (int command = 0; command < 8; command++)
        if (DrawMomentaryControl(game, window, x + dpi * commands[command].xOffset,
                                 stepY + dpi * 10.0f, commands[command].plus))
        {
            if (state->datePreset != 4)
            {
                state->datePreset = 4;
                state->customStartOrdinal = displayStart < first ? first : displayStart;
                state->customEndOrdinal = displayEnd > last ? last : displayEnd;
            }
            bool startCommand = command < 4;
            long long source = startCommand ? state->customStartOrdinal
                                            : state->customEndOrdinal;
            long long shifted = ShiftOrdinalDate(source, commands[command].monthDelta,
                                                  commands[command].yearDelta);
            if (shifted < first) shifted = first;
            if (shifted > last) shifted = last;
            if (startCommand && shifted <= state->customEndOrdinal)
                state->customStartOrdinal = shifted;
            else if (!startCommand && shifted >= state->customStartOrdinal)
                state->customEndOrdinal = shifted;
        }

    ComputeDateBounds(state, first, last, &displayStart, &displayEnd);
    wchar_t startText[32] = {};
    wchar_t endText[32] = {};
    FormatOrdinalDate(displayStart, startText, sizeof(startText) / sizeof(startText[0]));
    if (displayEnd >= last)
        wcscpy_s(endText, sizeof(endText) / sizeof(endText[0]), L"today");
    else
        FormatOrdinalDate(displayEnd, endText, sizeof(endText) / sizeof(endText[0]));
    for (int field = 0; field < 2; ++field)
    {
        const float left = field ? endX : x;
        PanelLabel(font, left, fieldY, dpi * 245.0f, dpi * 28.0f, dpi, PANEL_DATA_COLOUR,
                   field ? endText : startText);
        PanelLabel(font, left + dpi * 15, stepY, dpi * 75, dpi * 20, dpi, PANEL_DATA_COLOUR, L"Month");
        PanelLabel(font, left + dpi * 150, stepY, dpi * 65, dpi * 20, dpi, PANEL_DATA_COLOUR, L"Year");
    }

    return dpi * 148.0f;
}

// The first and last day a frame stands for. An archive bin is several days wide.
static long long FrameFirstDay(const StatsRenderDailyFrame* frame)
{
    return (long long)frame->year * 365 + frame->day;
}
static long long FrameLastDay(const StatsRenderDailyFrame* frame)
{
    long long first = FrameFirstDay(frame);
    return frame->lastOrdinal > first ? frame->lastOrdinal : first;
}

// The frames that hold any day of the selection. A bin that reaches over its edge is kept
// whole: its days cannot be told apart any more. PeriodShownIsWider says so to the reader.
static int FilterDateRange(const ChartInteractionState* state,
                            const StatsRenderDailyFrame* frames, int count,
                            long long durableStart, long long durableEnd,
                            const StatsRenderDailyFrame** filtered)
{
    if (!filtered || count <= 0)
    {
        if (filtered) *filtered = frames;
        return 0;
    }
    long long start = (long long)frames[0].year * 365 + frames[0].day;
    long long end = (long long)frames[count - 1].year * 365 + frames[count - 1].day;
    ComputeDateBounds(state,
                      durableStart >= 0 ? durableStart : start,
                      durableEnd >= 0 ? durableEnd : end,
                      &start, &end);

    int firstIndex = 0;
    while (firstIndex < count)
    {
        if (FrameLastDay(&frames[firstIndex]) >= start) break;
        firstIndex++;
    }
    int lastIndex = firstIndex;
    while (lastIndex < count)
    {
        if (FrameFirstDay(&frames[lastIndex]) > end) break;
        lastIndex++;
    }
    *filtered = frames + firstIndex;
    return lastIndex - firstIndex;
}

// True when the filtered frames hold recorded days from outside the selection, with a line
// that names the days they really cover. No figure drawn from them is one of the selection.
static bool PeriodShownIsWider(const ChartInteractionState* state,
                               const StatsRenderDailyFrame* frames, int count,
                               long long bucketWidth, long long durableStart,
                               long long durableEnd, wchar_t* text, size_t capacity)
{
    if (count <= 0 || bucketWidth <= 1 || durableStart < 0) return false;
    long long start = durableStart, end = durableEnd;
    ComputeDateBounds(state, durableStart, durableEnd, &start, &end);
    long long first = FrameFirstDay(&frames[0]), last = FrameLastDay(&frames[count - 1]);
    if (first >= start && last <= end) return false;
    wchar_t from[40], to[40];
    FormatOrdinalDate(first, from, sizeof(from) / sizeof(from[0]));
    FormatOrdinalDate(last, to, sizeof(to) / sizeof(to[0]));
    StatsFormat(text, capacity, STATS_TEXT_PERIOD_SHOWN, from, to, TextNumber((double)bucketWidth));
    return true;
}

// Without a selection a panel shows everything: the ring if it goes back further than the
// daily tail, whichever of them has more frames.
static bool RingGoesBackFurther(int ringCount, long long ringStart, int dayCount,
                                int firstYear, int firstDay)
{
    return ringCount >= 2 &&
           (dayCount <= 0 || ringStart < (long long)firstYear * 365 + firstDay);
}

static bool DateRangeFilterSelfTest(void)
{
    StatsRenderDailyFrame frames[6] = {};
    const int years[6] = { 1981, 1982, 1982, 1982, 1982, 1982 };
    const int days[6] = { 364, 0, 30, 31, 58, 59 };
    for (int i = 0; i < 6; i++)
    {
        frames[i].year = years[i];
        frames[i].day = days[i];
    }
    ChartInteractionState state = {};
    const StatsRenderDailyFrame* filtered = NULL;
    // Preset 6 (trailing twelve months) keeps all 6 of these frames, the same as
    // preset 5 ("All"): this fixture spans 1981/364..1982/059, which is 60 days,
    // so a trailing year contains it. That is not a weakness to paper over with
    // a number that looks more distinctive - it is the correct answer, and it is
    // why the two fixtures BELOW exist. A trailing window only differs from
    // "All" once the archive is longer than the window.
    const int expected[7] = { 1, 2, 5, 1, 2, 6, 6 };
    for (int preset = 0; preset < 7; preset++)
    {
        state.datePreset = preset;
        state.customStartOrdinal = (long long)1982 * 365 + 30;
        state.customEndOrdinal = (long long)1982 * 365 + 31;
        if (FilterDateRange(&state, frames, 6, -1, -1, &filtered) != expected[preset])
            return false;
    }

    // Bins of 32 days. June is days 151 to 180: it has days in the bins from 128 and from 160,
    // whichever month those bins began in, and none in the ones beside them.
    StatsRenderDailyFrame bins[5] = {};
    for (int i = 0; i < 5; i++)
    {
        bins[i].year = 1984;
        bins[i].day = 96 + i * 32;
        bins[i].lastOrdinal = 1984 * 365 + 96 + i * 32 + 31;
    }
    state.datePreset = 4;
    state.customStartOrdinal = (long long)1984 * 365 + 151;
    state.customEndOrdinal = (long long)1984 * 365 + 180;
    if (FilterDateRange(&state, bins, 5, -1, -1, &filtered) != 2 || filtered != bins + 1) return false;
    // One bin can hold the whole selection, and a bin may end before it.
    state.customStartOrdinal = (long long)1984 * 365 + 165;
    if (FilterDateRange(&state, bins, 5, -1, -1, &filtered) != 1 || filtered != bins + 2) return false;
    bins[2].lastOrdinal = 1984 * 365 + 164;
    if (FilterDateRange(&state, bins, 5, -1, -1, &filtered) != 0) return false;

    // An archive LONGER than a year, which is the case this default exists for.
    // Five ascending frames spanning 1980/100..1983/100; the window ends at the
    // last of them and reaches back 364 days, so 1982/200 (265 days before it)
    // is inside and 1982/100 (365 days before it) is not. Keeping two proves
    // both halves of the behaviour at once: the window CROPS - "All" keeps all
    // five - and it is a window rather than "just the newest point".
    StatsRenderDailyFrame spread[5] = {};
    const int spreadYears[5] = { 1980, 1981, 1982, 1982, 1983 };
    const int spreadDays[5] = { 100, 100, 100, 200, 100 };
    for (int i = 0; i < 5; i++)
    {
        spread[i].year = spreadYears[i];
        spread[i].day = spreadDays[i];
    }
    state.datePreset = 6;
    if (FilterDateRange(&state, spread, 5, -1, -1, &filtered) != 2) return false;
    if (filtered != spread + 3) return false;
    state.datePreset = 5;
    if (FilterDateRange(&state, spread, 5, -1, -1, &filtered) != 5) return false;
    // THE DEFAULT ITSELF, not a copy of its value. Everything above tests a
    // preset NUMBER; this tests the constant FindChartInteraction actually
    // assigns, so changing the default to anything that is not a trailing year
    // turns this red instead of leaving a green proof about a preset no panel
    // is ever given. (Writing `6` here instead was tried and it does exactly
    // that: the default can then be moved back to "All" with the suite green.)
    state.datePreset = CHART_DEFAULT_DATE_PRESET;
    long long start = 0;
    long long end = 0;
    // A trailing window is the same length whenever it is asked for, which is
    // the whole reason it is not "This year": opened on day 40 of a year it
    // still reaches back a full 365 days into the previous one.
    ComputeDateBounds(&state, 0, (long long)1982 * 365 + 40, &start, &end);
    if (end != (long long)1982 * 365 + 40 ||
        start != (long long)1982 * 365 + 40 - 364) return false;
    // ...and it never claims days the archive does not have.
    ComputeDateBounds(&state, (long long)1982 * 365 + 20,
                      (long long)1982 * 365 + 40, &start, &end);
    if (start != (long long)1982 * 365 + 20) return false;
    return true;
}

// Which of a warehouse's two histories the panel is currently drawing.
//
// The DAILY tail and the full-span BINNED ring both live in the same
// published building, and everything below reads whichever one the selection
// asked for through this, so the lane drawing, the resource ordering and the
// axis cannot end up disagreeing about which history they are describing.
//
// The tail is preferred whenever it covers the selection, because a warehouse
// panel is mostly opened to see the last few days and a month-wide average is a
// worse answer to that question than the daily line it replaces. The ring is
// what makes "This year" and "All" mean more than the days we happen to hold.
struct StorageDrawView
{
    const StorageRenderBuilding* building;
    bool useSpan;
    int count;             // frames available in the chosen history
    long long bucketWidth; // 1 while the tail is in use
};

static void StorageViewDate(const StorageDrawView* view, int frame, int* year, int* day)
{
    if (view->useSpan)
    {
        *year = view->building->span[frame].year;
        *day = view->building->span[frame].day;
        return;
    }
    *year = view->building->days[frame].year;
    *day = view->building->days[frame].day;
}

// One resource's reading on one drawn frame, or false for "not measured".
// A binned frame divides by the days that series was actually observed on, and
// stays absent when it was observed on none - never a fabricated zero, which
// would be indistinguishable from a warehouse that really was empty.
static bool StorageViewValue(const StorageDrawView* view, int frame, int resource,
                             double* quantity, double* capacity)
{
    if (view->useSpan)
        return StorageSpanRingValue(&view->building->span[frame], resource,
                                    quantity, capacity);
    const StorageRenderValue* value = &view->building->days[frame].values[resource];
    if (!value->present) return false;
    *quantity = value->quantity;
    *capacity = value->capacity;
    return true;
}

// Recorded days behind one resource's reading on one drawn frame.
static int StorageViewDays(const StorageDrawView* view, int frame, int resource)
{
    return view->useSpan ? view->building->span[frame].values[resource].observations
                         : view->building->days[frame].values[resource].present ? 1 : 0;
}

struct StorageDayCounts { int days, empty, full; };

static StorageDayCounts CountStorageDays(const StorageDrawView* view, int resource,
                                         int firstFrame, int frameCount)
{
    StorageDayCounts counts = {};
    for (int frame = firstFrame; frame < firstFrame + frameCount; ++frame)
    {
        if (view->useSpan)
        {
            const StorageSpanValue* value = &view->building->span[frame].values[resource];
            counts.days += value->observations;
            counts.empty += value->emptyDays;
            counts.full += value->fullDays;
            continue;
        }
        const StorageRenderValue* value = &view->building->days[frame].values[resource];
        if (!value->present) continue;
        ++counts.days;
        if (StorageDayIsEmpty(value->quantity)) ++counts.empty;
        if (StorageDayIsFull(value->quantity, value->capacity)) ++counts.full;
    }
    return counts;
}

static bool StorageLatestValue(const StorageDrawView* view, int resource,
                               int firstFrame, int frameCount,
                               double* capacity, double* quantity)
{
    for (int frame = firstFrame + frameCount - 1; frame >= firstFrame; --frame)
        if (StorageViewValue(view, frame, resource, quantity, capacity)) return true;
    *capacity = 0.0;
    *quantity = 0.0;
    return false;
}

static bool StorageResourceIsMeaningful(const StorageDrawView* view, int resource,
                                        int firstFrame, int frameCount)
{
    for (int frame = firstFrame; frame < firstFrame + frameCount; ++frame)
    {
        double quantity = 0.0;
        double capacity = 0.0;
        if (StorageViewValue(view, frame, resource, &quantity, &capacity) &&
            (capacity > 0.0 || quantity > 0.0))
            return true;
    }
    return false;
}

static int BuildStorageResourceOrder(const StorageDrawView* view,
                                     int firstDay, int dayCount)
{
    const StorageRenderBuilding* building = view->building;
    int count = 0;
    for (int resource = 0; resource < building->resourceCount; ++resource)
    {
        double capacity = 0.0;
        double quantity = 0.0;
        if (StorageResourceIsMeaningful(view, resource, firstDay, dayCount) &&
            StorageLatestValue(view, resource, firstDay, dayCount,
                               &capacity, &quantity))
            g_storageResourceOrder[count++] = resource;
    }
    for (int first = 0; first < count; ++first)
        for (int candidate = first + 1; candidate < count; ++candidate)
        {
            int currentResource = g_storageResourceOrder[first];
            int candidateResource = g_storageResourceOrder[candidate];
            double currentCapacity = 0.0, currentQuantity = 0.0;
            double candidateCapacity = 0.0, candidateQuantity = 0.0;
            StorageLatestValue(view, currentResource, firstDay, dayCount,
                               &currentCapacity, &currentQuantity);
            StorageLatestValue(view, candidateResource, firstDay, dayCount,
                               &candidateCapacity, &candidateQuantity);
            const StorageRenderResource* current = &building->resources[currentResource];
            const StorageRenderResource* next = &building->resources[candidateResource];
            double currentOccupancy = currentCapacity > 0.0
                ? currentQuantity / currentCapacity : (currentQuantity > 0.0 ? 1.0 : 0.0);
            double candidateOccupancy = candidateCapacity > 0.0
                ? candidateQuantity / candidateCapacity : (candidateQuantity > 0.0 ? 1.0 : 0.0);
            bool before = candidateOccupancy > currentOccupancy ||
                (candidateOccupancy == currentOccupancy &&
                 (next->key < current->key ||
                  (next->key == current->key && strcmp(next->name, current->name) < 0)));
            if (before)
            {
                g_storageResourceOrder[first] = candidateResource;
                g_storageResourceOrder[candidate] = currentResource;
            }
        }
    return count;
}

// --- Empty-lane culling --------------------------------------------------------
// A warehouse reserves a lane for every resource its definition can hold, so a
// general-goods depot stocking gravel and boards drew that pair plus thirty-odd
// flat zero lines and the reader had to hunt for the two that meant anything.
//
// THE RULE, in one place so it can be overruled in one place. A resource is
// CULLED from the currently displayed range when either
//   (a) it has no observation in that range at all, or
//   (b) every observation it does have reads zero stored.
//
// (a) is the distinction the whole history system is built on and this must not
// blur it: an unobserved day or an unobserved bucket is ABSENT, not a measured
// zero (see StorageViewValue and StorageSpanRingValue), so "nothing was recorded"
// and "we recorded an empty shelf" arrive here as different answers and only the
// first is a gap in the data.
//
// (b) is a JUDGEMENT CALL and it is the lossy half. A resource that genuinely sat
// at exactly zero for the whole range - a silo that ran dry before the selection
// began and stayed dry - is hidden even though its zero is real, measured and
// distinguishable from absent. Chosen because a flat zero line carries no shape,
// which is the only thing a graph is for, and the vanilla stored-resources list
// on the same panel already says the warehouse holds none of it. Deleting the
// `quantity > 0.0` test below reverts to "hide only what was never observed".
//
// Note this is deliberately about the STORED QUANTITY, not the capacity that
// StorageResourceIsMeaningful tests: capacity is exactly what a resource the
// warehouse merely *could* hold does have, so a capacity test culls nothing.
static bool StorageResourceStockedInRange(const StorageDrawView* view, int resource,
                                          int firstFrame, int frameCount)
{
    for (int frame = firstFrame; frame < firstFrame + frameCount; ++frame)
    {
        double quantity = 0.0;
        double capacity = 0.0;
        if (StorageViewValue(view, frame, resource, &quantity, &capacity) &&
            quantity > 0.0)
            return true;
    }
    return false;
}

// Compacts g_storageResourceOrder down to the lanes worth drawing, preserving the
// order BuildStorageResourceOrder chose, and reports how many it removed.
//
// The frame window is the DISPLAYED one, not the whole history, which is what
// makes the visible set re-decide itself every time the date controls move - the
// panel recomputes this on each draw, so there is no cached decision to go stale.
//
// It will not hide the last lane. If nothing at all was stocked in the range the
// order is returned untouched, `*culled` is 0 and `*fellBack` is true, because a
// graph area with no series and no explanation is a worse answer than the
// cluttered one; the caller draws the un-culled lanes and says why underneath.
// `*fellBack` is what separates that from the ordinary "nothing needed culling".
static int CullStorageResourceOrder(const StorageDrawView* view, int orderedCount,
                                    int firstFrame, int frameCount,
                                    int* culled, bool* fellBack)
{
    if (culled) *culled = 0;
    if (fellBack) *fellBack = false;
    if (orderedCount <= 0 || frameCount <= 0) return orderedCount;
    int kept = 0;
    for (int index = 0; index < orderedCount; ++index)
        if (StorageResourceStockedInRange(view, g_storageResourceOrder[index],
                                          firstFrame, frameCount))
            g_storageResourceOrder[kept++] = g_storageResourceOrder[index];
    if (kept == 0)
    {
        // Nothing was moved: every write above is guarded by the keep test, so
        // the caller's order is still exactly as it was handed in.
        if (fellBack) *fellBack = true;
        return orderedCount;
    }
    if (culled) *culled = orderedCount - kept;
    return kept;
}

// Proves the four claims the culling rule makes, on both of the warehouse's
// histories. A failure disarms culling rather than standing the panel down -
// see StatsRenderInstall for why this one is not fatal.
//
// The fixture is a static because StorageRenderBuilding is a third of a megabyte
// (two histories x 128 resource slots); it runs once, at install, before any hook
// is live, which is also why it may borrow g_storageResourceOrder.
static bool StorageCullSelfTest(void)
{
    static StorageRenderBuilding building;
    memset(&building, 0, sizeof(building));
    building.resourceCount = 4;
    building.dayCount = 8;
    // 0 stocked in the FIRST half only, 1 never observed at all, 2 observed and
    // measured empty on every day, 3 stocked in the SECOND half only.
    for (int day = 0; day < building.dayCount; ++day)
    {
        StorageRenderDay* frame = &building.days[day];
        frame->year = 1982;
        frame->day = day;
        frame->complete = 1;
        frame->values[0].present = 1;
        frame->values[0].quantity = day < 4 ? 50.0 : 0.0;
        frame->values[0].capacity = 100.0;
        frame->values[1].present = 0;   // ABSENT: nothing was recorded
        frame->values[2].present = 1;   // recorded, and what was recorded is zero
        frame->values[2].quantity = 0.0;
        frame->values[2].capacity = 100.0;
        frame->values[3].present = 1;
        frame->values[3].quantity = day < 4 ? 0.0 : 70.0;
        frame->values[3].capacity = 100.0;
    }
    StorageDrawView view;
    view.building = &building;
    view.useSpan = false;
    view.count = building.dayCount;
    view.bucketWidth = 1;

    // Claim 0: absent and measured-zero really are different inputs here, so the
    // rule below is choosing to treat them alike rather than being unable to tell.
    double quantity = 0.0;
    double capacity = 0.0;
    if (StorageViewValue(&view, 0, 1, &quantity, &capacity)) return false;
    if (!StorageViewValue(&view, 0, 2, &quantity, &capacity) || quantity != 0.0)
        return false;

    // Claim 1: over the whole range the two stocked resources survive, in the
    // order they were given, and both empty ones go.
    int culled = -1;
    bool fellBack = true;
    g_storageResourceOrder[0] = 0;
    g_storageResourceOrder[1] = 1;
    g_storageResourceOrder[2] = 2;
    g_storageResourceOrder[3] = 3;
    if (CullStorageResourceOrder(&view, 4, 0, 8, &culled, &fellBack) != 2 ||
        culled != 2 || fellBack ||
        g_storageResourceOrder[0] != 0 || g_storageResourceOrder[1] != 3)
        return false;

    // Claim 2 - the one the feature is for: the SAME building, two different
    // displayed ranges, two different visible sets. This is what a decision taken
    // once when the panel opened could not do.
    g_storageResourceOrder[0] = 0;
    g_storageResourceOrder[1] = 1;
    g_storageResourceOrder[2] = 2;
    g_storageResourceOrder[3] = 3;
    if (CullStorageResourceOrder(&view, 4, 0, 4, &culled, &fellBack) != 1 ||
        culled != 3 || fellBack || g_storageResourceOrder[0] != 0)
        return false;
    g_storageResourceOrder[0] = 0;
    g_storageResourceOrder[1] = 1;
    g_storageResourceOrder[2] = 2;
    g_storageResourceOrder[3] = 3;
    if (CullStorageResourceOrder(&view, 4, 4, 4, &culled, &fellBack) != 1 ||
        culled != 3 || fellBack || g_storageResourceOrder[0] != 3)
        return false;

    // Claim 3: it never hides everything. Offered only the absent one and the
    // measured-empty one, it keeps both, reports nothing culled, and leaves the
    // order exactly as it found it so the caller can draw it unchanged.
    g_storageResourceOrder[0] = 1;
    g_storageResourceOrder[1] = 2;
    if (CullStorageResourceOrder(&view, 2, 0, 8, &culled, &fellBack) != 2 ||
        culled != 0 || !fellBack ||
        g_storageResourceOrder[0] != 1 || g_storageResourceOrder[1] != 2)
        return false;
    // An empty selection is the same answer: cull nothing rather than everything.
    // It is NOT the fallback, though - there was no range to judge against.
    g_storageResourceOrder[0] = 0;
    if (CullStorageResourceOrder(&view, 1, 0, 0, &culled, &fellBack) != 1 ||
        culled != 0 || fellBack)
        return false;

    // Claim 4: the binned SPAN history obeys the same two rules, because a range
    // wider than the daily tail is drawn from the ring and a bucket nothing was
    // observed in must not read as a measured zero there either.
    building.spanCount = 2;
    building.spanBucketWidth = 4;
    for (int bucket = 0; bucket < 2; ++bucket)
    {
        StorageSpanBucket* frame = &building.span[bucket];
        frame->bucket = bucket;
        frame->year = 1982;
        frame->day = bucket * 4;
        frame->observedDays = 4;
        frame->values[0].observations = bucket == 0 ? 4 : 0;  // absent in bucket 1
        frame->values[0].quantityTotal = bucket == 0 ? 200.0 : 0.0;
        frame->values[0].capacityTotal = bucket == 0 ? 400.0 : 0.0;
        frame->values[2].observations = 4;                    // observed, all zero
        frame->values[2].quantityTotal = 0.0;
        frame->values[2].capacityTotal = 400.0;
    }
    view.useSpan = true;
    view.count = building.spanCount;
    view.bucketWidth = building.spanBucketWidth;
    g_storageResourceOrder[0] = 0;
    g_storageResourceOrder[1] = 2;
    if (CullStorageResourceOrder(&view, 2, 0, 1, &culled, &fellBack) != 1 ||
        culled != 1 || fellBack || g_storageResourceOrder[0] != 0)
        return false;
    // Bucket 1 alone: resource 0 is unobserved there, so it is culled too - and
    // with nothing left the fallback returns both, unchanged.
    g_storageResourceOrder[0] = 0;
    g_storageResourceOrder[1] = 2;
    if (CullStorageResourceOrder(&view, 2, 1, 1, &culled, &fellBack) != 2 ||
        culled != 0 || !fellBack ||
        g_storageResourceOrder[0] != 0 || g_storageResourceOrder[1] != 2)
        return false;
    return true;
}

// Names the good that ran empty, and the one that was full, on the largest share of its days.
// `order` is every good shown for the period, on this page or another.
static void DrawStorageSummary(const StorageDrawView* view, const int* order, int count,
                               int firstFrame, int frameCount, bool wider, void* font, float x,
                               float y, float dpi)
{
    int worst[2] = { -1, -1 };
    double share[2] = {};
    for (int i = 0; i < count; ++i)
    {
        StorageDayCounts days = CountStorageDays(view, order[i], firstFrame, frameCount);
        if (days.days <= 0) continue;
        const int hits[2] = { days.empty, days.full };
        for (int kind = 0; kind < 2; ++kind)
            if (hits[kind] > 0 && (double)hits[kind] / days.days > share[kind])
            {
                share[kind] = (double)hits[kind] / days.days;
                worst[kind] = order[i];
            }
    }
    wchar_t line[256] = {};
    for (int kind = 0; kind < 2; ++kind)
    {
        if (worst[kind] < 0) continue;
        wchar_t name[24] = {}, part[128];
        FriendlyResourceName(view->building->resources[worst[kind]].name, name,
                             sizeof(name) / sizeof(name[0]));
        // Neither 0% of something that happened nor 100% of something that did not always.
        double percent = share[kind] * 100.0;
        if (percent < 1.0) percent = 1.0;
        if (percent > 99.0 && share[kind] < 1.0) percent = 99.0;
        // A share of days that are not all in the selection is only near the one asked for.
        wchar_t figure[40];
        swprintf_s(figure, sizeof(figure) / sizeof(figure[0]), L"%ls%.0f", wider ? L"~" : L"", percent);
        StatsFormat(part, sizeof(part) / sizeof(part[0]),
                    kind ? STATS_TEXT_STORAGE_MOST_FULL : STATS_TEXT_STORAGE_MOST_EMPTY,
                    name, figure);
        if (line[0]) wcscat_s(line, sizeof(line) / sizeof(line[0]), L"  |  ");
        wcscat_s(line, sizeof(line) / sizeof(line[0]), part);
    }
    PrintText(font, x, y, line[0] ? PANEL_DATA_COLOUR : PANEL_AXIS_COLOUR,
              line[0] ? line : StatsText(STATS_TEXT_STORAGE_NEVER));
    TooltipHitTest(TT_DOMAIN_STORAGE, TT_STORAGE_SUMMARY, NULL,
                   x, y - dpi * 3.0f, x + dpi * 522.0f, y + dpi * 19.0f);
}

// The first good of the page to draw. Turning a page takes effect on the next frame.
// Keep the game's click centres; cover its native expand glyph with the
// same buttons as the presets, showing direction rather than +/-.
static bool PageButton(void* game, void* window, void* font, float cx, float cy, float dpi, bool next)
{
    const bool clicked = DrawMomentaryControl(game, window, cx, cy, next);
    const float half = dpi * 13.0f;
    DrawControlFill(cx - half, cy - half, half * 2, half * 2, dpi, false);
    DrawControlOutline(cx - half, cy - half, half * 2, half * 2, dpi, false);
    PanelLabel(font, cx - half, cy - half, half * 2, half * 2, dpi, PANEL_DATA_COLOUR, next ? L">" : L"<");
    return clicked;
}

static int DrawStoragePager(void* game, void* window, ChartInteractionState* state, int count,
                            int perPage, void* font, float x, float y, float dpi)
{
    int last = (count - 1) / perPage;
    if (state->seriesPage > last) state->seriesPage = last;
    if (state->seriesPage < 0) state->seriesPage = 0;
    int page = state->seriesPage, first = page * perPage;
    wchar_t text[96];
    StatsFormat(text, sizeof(text) / sizeof(text[0]), STATS_TEXT_STORAGE_PAGE,
                TextNumber(first + 1), TextNumber(first + perPage < count ? first + perPage : count),
                TextNumber(count));
    PrintText(font, x + dpi * 28.0f, y, PANEL_DATA_COLOUR, text);
    // A control only where there is a page to go to.
    if (page > 0 && PageButton(game, window, font, x, y + dpi * 10.0f, dpi, false))
        --state->seriesPage;
    if (page < last && PageButton(game, window, font, x + dpi * 200.0f, y + dpi * 10.0f, dpi, true))
        ++state->seriesPage;
    return first;
}

bool StatsRenderDrawStorageHistory(void* game, void* windowPointer,
                                   const StorageRenderBuilding* building,
                                   int interactionEnabled, float* newBottom)
{
    if (!windowPointer || !newBottom || !g_printLeftUnicode ||
        (interactionEnabled && !game) ||
        (building && (building->resourceCount < 0 ||
         building->resourceCount > STORAGE_MAX_TOTAL_ENTRIES ||
         building->dayCount < 0 || building->dayCount > STORAGE_RENDER_DAYS ||
         building->spanCount < 0 || building->spanCount > STORAGE_RENDER_SPAN_FRAMES ||
         building->spanBucketWidth < 0)))
        return RejectStorageChart(0x001, "arguments_or_snapshot_bounds");
    unsigned char* window = (unsigned char*)windowPointer;
    if (!StatsSampleRange(window, W_BOTTOM + sizeof(float)) ||
        !StatsSampleRange(g_exeBase + P_DPI, sizeof(float)) ||
        !StatsSampleRange(g_exeBase + P_PANEL_FONT, sizeof(void*)))
        return RejectStorageChart(0x002, "window_or_layout_unreadable");
    float dpi = LayoutFloat(P_DPI);
    float bottom = *(float*)(window + W_BOTTOM);
    void* font = *(void**)(g_exeBase + P_PANEL_FONT);
    if (!_finite(dpi) || dpi < 0.25f || dpi > 8.0f || !_finite(bottom) || !font)
        return RejectStorageChart(0x004, "dpi_bottom_or_font_invalid");
    float x = *(float*)(window + W_X) + *(float*)(window + W_OFFX) + dpi * 30.0f;
    float y = bottom + dpi * 5.0f;
    if (!_finite(x) || !_finite(y)) return RejectStorageChart(0x008, "coordinates_invalid");

    if (!building || building->resourceCount == 0 ||
        (building->dayCount < 2 && building->spanCount < 2))
    {
        PanelHeading(font, x, y, dpi * 522, dpi * 25, dpi, L"Daily-average storage history");
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, y + dpi * 30.0f,
                           PANEL_DATA_COLOUR, L"%ls", L"Collecting daily data...");
        *newBottom = bottom + dpi * 64.0f;
        bool valid = _finite(*newBottom) && *newBottom > bottom &&
                     *newBottom - bottom <= 1200.0f;
        return valid ? true : RejectStorageChart(0x200, "collecting_bottom");
    }

    // Per-frame hover state for this panel (shared tooltip engine). Done before the
    // first draw so every lane below can hit-test the same cursor reading.
    const float scrollPixels = TooltipBeginFrame(window, TT_DOMAIN_STORAGE,
        g_statsRuntimeFeatures.storageTooltips != 0, NULL);

    ChartInteractionState* state = FindChartInteraction(building->loadState,
        building->logicalId, building->generation, 2);
    if (!state) return RejectStorageChart(0x010, "interaction_state_unavailable");

    // The archive's real extent, which is NOT the days we are holding. Before
    // this, storage and station passed -1/-1 here and every date preset was
    // computed from the visible tail, so "This year" quietly meant "this year, as
    // far as the tail reaches". spanCount == 0 is the only honest "unset":
    // the struct is zero-initialised, so ordinal 0 and "no data" share their bits.
    long long durableStart = -1;
    long long durableEnd = -1;
    if (building->spanCount > 0)
    {
        durableStart = building->durableStartOrdinal;
        durableEnd = building->durableEndOrdinal;
    }

    // Which history answers the selection. The rule is containment, not overlap:
    // the tail is used only when it holds EVERY day of the selection that the
    // archive actually has. A selection that merely overlaps the tail would draw
    // the handful of days that happen to be in it and silently omit the rest,
    // which reads as a complete answer and is not one.
    //
    // The comparison is against the selection clipped to the durable span, so a
    // preset that runs to the end of the calendar month - past the last day
    // collected - still counts as covered by the tail. Otherwise "This month",
    // the default view of a warehouse, would fall to buckets on every panel.
    StorageDrawView view;
    view.building = building;
    view.useSpan = false;
    view.count = building->dayCount;
    view.bucketWidth = 1;
    if (building->spanCount > 0 && durableStart >= 0)
    {
        long long selectionStart = durableStart;
        long long selectionEnd = durableEnd;
        ComputeDateBounds(state, durableStart, durableEnd, &selectionStart, &selectionEnd);
        if (selectionStart < durableStart) selectionStart = durableStart;
        if (selectionEnd > durableEnd) selectionEnd = durableEnd;
        long long tailStart = building->dayCount > 0
            ? (long long)building->days[0].year * 365 + building->days[0].day : 0;
        long long tailEnd = building->dayCount > 0
            ? (long long)building->days[building->dayCount - 1].year * 365 +
              building->days[building->dayCount - 1].day : -1;
        bool coveredByTail = building->dayCount > 0 && selectionEnd >= selectionStart &&
                             selectionStart >= tailStart && selectionEnd <= tailEnd;
        if (!coveredByTail)
        {
            view.useSpan = true;
            view.count = building->spanCount;
            view.bucketWidth = building->spanBucketWidth;
        }
    }

    TooltipSetRange(view.bucketWidth, durableStart, durableEnd);
    memset(g_storageDateFrameScratch, 0, sizeof(g_storageDateFrameScratch));
    for (int frame = 0; frame < view.count; ++frame)
    {
        StorageViewDate(&view, frame, &g_storageDateFrameScratch[frame].year,
                        &g_storageDateFrameScratch[frame].day);
        // Stable storage lineage and generation already guard entity continuity.
        g_storageDateFrameScratch[frame].epochHash = 0;
        if (view.useSpan)
            g_storageDateFrameScratch[frame].lastOrdinal = building->span[frame].lastOrdinal;
    }

    bool controlsActive = interactionEnabled && g_statsRuntimeFeatures.dateControls &&
                          (building->dayCount >= 2 || view.count >= 2);
    float plannedControlsHeight = controlsActive ? dpi * 148.0f : 0.0f;
    // Under the controls: the days covered if they are not the ones selected, the empty/full
    // line and, when the goods do not fit, the pager.
    const float periodRow = dpi * 22.0f, summaryRow = dpi * 24.0f, pagerRow = dpi * 26.0f;
    float fixedHeight = dpi * 82.0f + periodRow + summaryRow + pagerRow + plannedControlsHeight;
    int maximumVisible = dpi > 0.0f
        ? (int)((1200.0f - fixedHeight) / (dpi * 112.0f)) : 0;
    if (maximumVisible > 5) maximumVisible = 5;
    if (maximumVisible <= 0) return RejectStorageChart(0x020, "height_preflight");

    // The title carries the RESOLUTION, because it is the one thing about this
    // chart the reader cannot work out by looking at it. A range wider than the
    // daily tail is drawn as multi-day averages, and a heading that still said
    // "Daily-average" over 16-day means would be a chart that lies about its own
    // units - the reader would take a fortnight's smoothing for a daily reading
    // and conclude the warehouse was far steadier than it is.
    wchar_t heading[96] = L"Daily-average storage history";
    if (view.useSpan && view.bucketWidth > 1)
        swprintf_s(heading, _countof(heading), L"Storage history - %d-day averages", (int)view.bucketWidth);
    PanelHeading(font, x, y, dpi * 522, dpi * 25, dpi, heading);
    // The block title explains the whole block (what a "daily average" of a stock is).
    TooltipHitTest(TT_DOMAIN_STORAGE, TT_STORAGE_TITLE, NULL,
                   x, y - dpi * 4.0f, x + dpi * 525.0f, y + dpi * 25.0f);
    void* axisFont = AxisFontOr(font);
    float controlsHeight = 0.0f;
    if (controlsActive)
        controlsHeight = DrawDateRangeControls(game, window, state,
            g_storageDateFrameScratch, view.count, durableStart, durableEnd, axisFont,
            x, y + dpi * 28.0f, dpi);
    const StatsRenderDailyFrame* filteredFrames = g_storageDateFrameScratch;
    const bool filtered = interactionEnabled && g_statsRuntimeFeatures.dateControls;
    int filteredCount = filtered
        ? FilterDateRange(state, g_storageDateFrameScratch, view.count,
                          durableStart, durableEnd, &filteredFrames)
        : view.count;
    wchar_t shown[160];
    const bool wider = filtered && PeriodShownIsWider(state, filteredFrames, filteredCount,
        view.bucketWidth, durableStart, durableEnd, shown, sizeof(shown) / sizeof(shown[0]));
    int firstDay = filteredCount > 0 ? (int)(filteredFrames - g_storageDateFrameScratch) : 0;

    // Match the factory detailed chart: descriptors reserve stable lanes while
    // the selected period controls only the points rendered inside those lanes.
    int orderedCount = BuildStorageResourceOrder(&view, 0, view.count);
    // ...and then drop the lanes the reader has no use for. This runs on EVERY
    // draw, against the FILTERED window, which is what makes the visible set
    // re-decide itself whenever the date controls move - a set chosen once when
    // the panel opened would keep hiding a resource the new range does contain.
    // The ordering above is left alone, so a lane that survives sits exactly
    // where it always did relative to the other survivors.
    int culledCount = 0;
    bool cullFellBack = false;
    if (g_statsRuntimeFeatures.storageCullEmpty &&
        InterlockedCompareExchange(&g_storageCullProven, 0, 0))
        orderedCount = CullStorageResourceOrder(&view, orderedCount, firstDay,
                                                filteredCount, &culledCount,
                                                &cullFellBack);
    if (orderedCount <= 0)
    {
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, y + controlsHeight + dpi * 40.0f,
                           PANEL_DATA_COLOUR, L"%ls",
                           L"No storage resources in selected period");
        *newBottom = y + controlsHeight + dpi * 75.0f;
        TooltipEndFrame(window, dpi, font,
                        *newBottom > bottom ? *newBottom : bottom, scrollPixels);
        bool valid = _finite(*newBottom) && *newBottom > bottom &&
                     *newBottom - bottom <= 1200.0f;
        return valid ? true : RejectStorageChart(0x080, "empty_resources_bottom");
    }
    float headerY = y + controlsHeight + dpi * 34.0f;
    float laneTop = y + controlsHeight + dpi * 40.0f;
    if (wider)
    {
        PrintText(axisFont, x, headerY, PANEL_LABEL_COLOUR, shown);
        headerY += periodRow;
        laneTop += periodRow;
    }
    if (filteredCount > 0 && !cullFellBack)
    {
        DrawStorageSummary(&view, g_storageResourceOrder, orderedCount, firstDay, filteredCount,
                           wider, axisFont, x, headerY, dpi);
        headerY += summaryRow;
        laneTop += summaryRow;
    }
    int firstVisible = 0;
    // Pages are turned with the game's own control. Without it the goods that do not fit are
    // counted below instead.
    const bool paged = interactionEnabled && orderedCount > maximumVisible &&
                       InterlockedCompareExchange(&g_interactionEnabled, 0, 0) > 0;
    if (paged)
    {
        firstVisible = DrawStoragePager(game, window, state, orderedCount, maximumVisible,
                                        axisFont, x, headerY, dpi);
        laneTop += pagerRow;
    }
    const int visibleCount = orderedCount - firstVisible < maximumVisible
        ? orderedCount - firstVisible : maximumVisible;
    static const C3DColor colors[5] = {
        { 0.32f, 0.025f, 0.015f, 1.0f },
        { 0.09f, 0.24f, 0.31f, 1.0f },
        { 0.42f, 0.25f, 0.02f, 1.0f },
        { 0.18f, 0.31f, 0.13f, 1.0f },
        { 0.31f, 0.12f, 0.29f, 1.0f },
    };
    for (int visible = 0; visible < visibleCount; ++visible)
    {
        int resource = g_storageResourceOrder[firstVisible + visible];
        const StorageRenderResource* descriptor = &building->resources[resource];
        memset(g_storageSeriesScratch, 0, sizeof(g_storageSeriesScratch));
        double maximum = 0.0;
        double latestQuantity = 0.0;
        double latestCapacity = 0.0;
        int presentCount = 0;
        for (int index = 0; index < filteredCount; ++index)
        {
            int sourceFrame = firstDay + index;
            int frameYear = 0;
            int frameDay = 0;
            StorageViewDate(&view, sourceFrame, &frameYear, &frameDay);
            double quantity = 0.0;
            double capacity = 0.0;
            bool present = StorageViewValue(&view, sourceFrame, resource,
                                            &quantity, &capacity);
            for (int series = 0; series < 2; ++series)
            {
                RenderDay* point = &g_storageSeriesScratch[series][index];
                point->year = frameYear;
                point->day = frameDay;
                point->epochHash = 0;
                point->present = present ? 1 : 0;
                point->observedDays = present ? StorageViewDays(&view, sourceFrame, resource) : 0;
                point->quantity = series == 0 ? quantity : capacity;
            }
            if (present)
            {
                latestQuantity = quantity;
                latestCapacity = capacity;
                if (quantity > maximum) maximum = quantity;
                if (capacity > maximum) maximum = capacity;
                ++presentCount;
            }
        }
        wchar_t name[64] = {};
        FriendlyResourceName(descriptor->name, name, sizeof(name) / sizeof(name[0]));
        const wchar_t* unit = StockUnit(descriptor->unitKind);
        const bool haveCapacity = presentCount > 0 && StorageHasCapacity(latestCapacity);
        float titleY = laneTop + dpi * 112.0f * (float)visible;
        float graphX = x + dpi * 58.0f;
        float graphY = titleY + dpi * 26.0f;
        float graphWidth = dpi * 464.0f;
        float graphHeight = dpi * 62.0f;
        if (haveCapacity)
            FillIndicator(x, graphY, graphHeight, dpi, latestQuantity / latestCapacity);
        // Hover: the lane's label row plus its graph rect, in panel-draw space.
        const float laneRight = graphX + graphWidth, laneBottom = graphY + graphHeight;
        TooltipHitTest(TT_DOMAIN_STORAGE, TT_STORAGE_LANE, name,
                       x, titleY - dpi * 4.0f, laneRight, laneBottom);
        if (presentCount > 0 && g_ttHave && g_frameCursorY >= titleY - dpi * 4.0f &&
            g_frameCursorY <= laneBottom)
        {
            if (haveCapacity)
            {
                StorageDayCounts days = CountStorageDays(&view, resource, firstDay, filteredCount);
                wchar_t note[160];
                StatsFormat(note, sizeof(note) / sizeof(note[0]), STATS_TEXT_STORAGE_LANE_DAYS,
                            TextNumber(days.empty), TextNumber(days.full), TextNumber(days.days));
                TooltipNote(TT_STORAGE_LANE, note);
            }
            TooltipHitPoint(g_storageSeriesScratch[0], filteredCount, graphX, graphY, graphWidth,
                            graphHeight, dpi, unit, 1);
        }
        if (haveCapacity)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, titleY,
                               PANEL_DATA_COLOUR, L"%ls  %.1f / %.1f %ls  (%.0f%% full)",
                               name, latestQuantity, latestCapacity, unit, latestQuantity * 100.0 / latestCapacity);
        else if (presentCount > 0)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, titleY,
                               PANEL_DATA_COLOUR, L"%ls  %.1f %ls", name, latestQuantity, unit);
        else
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, titleY,
                               PANEL_AXIS_COLOUR, L"%ls - no data in selected period", name);
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, graphY,
                           PANEL_AXIS_COLOUR, maximum > 0.0 && maximum < 1.0 ? L"%.1f" : L"%.0f", maximum);
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x,
                           graphY + graphHeight - dpi * 16.0f,
                           PANEL_AXIS_COLOUR, L"%ls", L"0");
        DrawGraphRule(graphX, graphX + graphWidth, graphY, dpi);
        DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight * 0.5f, dpi);
        DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight, dpi);
        bool drew = false;
        if (presentCount >= 2)
            drew = DrawGraphSegments(g_storageSeriesScratch[0], filteredCount,
                graphX, graphY, graphWidth, graphHeight, dpi, 0.0, maximum,
                &colors[visible], 3.25f, false, 0.0f);
        if (!drew && presentCount > 0)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, graphX + dpi * 140.0f,
                               graphY + dpi * 22.0f, PANEL_AXIS_COLOUR,
                               L"%ls", L"Collecting daily data...");
    }
    float footerY = laneTop + dpi * (112.0f * (float)visibleCount);
    if (filteredCount > 0)
        DrawTimeAxis(filteredFrames, filteredCount, axisFont,
                     x + dpi * 58.0f, footerY - dpi * 24.0f,
                     dpi * 464.0f, dpi, true);
    if (orderedCount > visibleCount && !paged)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont,
                           x + dpi * 330.0f, footerY,
                           PANEL_AXIS_COLOUR, L"+%d resources not shown",
                           orderedCount - visibleCount);
    // A culled lane must never be a SILENT omission: "where did gravel go" has to
    // have an answer on the panel itself. The two notes are different facts and
    // sit in the free left half of the footer, clear of the "+N not shown" cap
    // notice above, which counts lanes lost to height rather than to emptiness.
    if (cullFellBack)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, footerY,
                           PANEL_AXIS_COLOUR, L"%ls",
                           L"Nothing stored in this range - showing all resources");
    else if (culledCount > 0)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, footerY,
                           PANEL_AXIS_COLOUR, L"%d hidden (nothing stored in range)",
                           culledCount);
    *newBottom = footerY + dpi * 28.0f;
    // Probe, then the hovered lane's tooltip LAST so it sits above the lanes.
    TooltipProbe("storage", window, TT_DOMAIN_STORAGE, building->logicalId,
                 g_statsRuntimeFeatures.storageTooltips != 0);
    TooltipEndFrame(window, dpi, font,
                    *newBottom > bottom ? *newBottom : bottom, scrollPixels);
    bool valid = _finite(*newBottom) && *newBottom > bottom &&
                 *newBottom - bottom <= 1200.0f;
    return valid ? true : RejectStorageChart(0x100, "final_bottom");
}

// --- Mine extraction lane ------------------------------------------------------
static const C3DColor kExtractionColour = { 0.32f, 0.025f, 0.015f, 1.0f };

// 2026-11-24 exe, extraction builder 0x7C4190 (after the hook's visibility
// and ore/gravel checks). 0x7C4235..0x7C428C uses X+offX+20, Y+offY+40,
// and Y+offY+105. The status at 0x7C5754 is another 110 to the right
// (0x7C4385), in the 17px font. Keep the whole first line clear, and end
// above the earliest workers row at 105, not on the 530-wide row at 129
// (0x7C58A2..0x7C5905). The taller factory trace would reach that row.
//
// In mode 2, width = 665 (0x726313, stored at 0x7288D7), offX = -305
// (0x724C69), and the scrollbar starts at content X+598 (WindowTextRoom).
// Keep the factory's 130-wide, right-anchored trace but inset it by 90,
// not 130: X+445..575 leaves 23 before the bar and 315 for further status
// lines. The native builder doesn't expose their lengths; exceptional stacks
// of long translated warnings can still run past that gutter.
static bool DrawMineSparkline(unsigned char* window, const MineRenderBuilding* building,
                              void* font, float baseX, float dpi, const wchar_t* name,
                              const wchar_t* flowUnit)
{
    if (!StatsSampleRange(window + W_Y, sizeof(float)) || !StatsSampleRange(window + W_OFFY, sizeof(float)) ||
        !StatsSampleRange(window + W_WIDTH, sizeof(float))) return false;
    const float baseY = *(float*)(window + W_Y) + *(float*)(window + W_OFFY);
    float width = *(float*)(window + W_WIDTH);
    if (width == 0.0f) width = dpi * 665.0f; // before the frame pass
    if (!_finite(baseY) || !_finite(width) || width < dpi * 664.0f || width > dpi * 1024.0f)
        return false;
    // If the frame widens before offX changes, also respect the actual frame
    // edge. Do not move back into the warning column to fit a broken offset.
    const float anchor = baseX + width - dpi * 90.0f;
    const float limit = *(float*)(window + W_X) + width * 0.5f - dpi * 46.0f;
    const float right = anchor < limit ? anchor : limit;
    const float plotWidth = dpi * 130.0f;
    const float plotX = right - plotWidth;
    if (plotX < baseX + dpi * 440.0f) return false;
    const float titleY = baseY + dpi * 60.0f;
    const float plotY = titleY + dpi * 21.0f;
    const float plotHeight = dpi * 19.0f;
    PanelLabel(font, plotX, titleY, plotWidth, dpi * 18, dpi, PANEL_LABEL_COLOUR,
               StatsText(STATS_TEXT_EXTRACTION));
    TooltipHitTest(TT_DOMAIN_MINE, TT_MINE_EXTRACTION, name,
                   plotX, titleY, right, plotY + plotHeight);

    // Unlike the range-selectable lane, this is the recent unbinned tail. Read
    // the point now, before the larger chart replaces the scratch and hover range.
    const int n = building ? building->dayCount : 0;
    const int first = n > RENDER_HISTORY_DAYS ? n - RENDER_HISTORY_DAYS : 0;
    const int count = n - first;
    int present = 0;
    double maximum = 0.0;
    for (int i = 0; i < count; ++i)
    {
        const MineRenderDay& day = building->days[first + i];
        RenderDay& point = g_mineSeriesScratch[i];
        point = {};
        point.year = day.year;
        point.day = day.day;
        if (!day.extractedValid) continue;
        point.present = point.observedDays = 1;
        point.quantity = day.extracted;
        if (day.extracted > maximum) maximum = day.extracted;
        ++present;
    }
    if (present >= 2 && DrawGraphSegments(g_mineSeriesScratch, count, plotX, plotY,
            plotWidth, plotHeight, dpi, 0.0, maximum, &kExtractionColour, 3.25f, false, 0.0f))
        TooltipHitPoint(g_mineSeriesScratch, count, plotX, plotY, plotWidth, plotHeight,
                        dpi, flowUnit, SPARK_PRECISION);
    else
        PanelLabel(font, plotX, plotY, plotWidth, plotHeight, dpi, PANEL_DATA_COLOUR,
                   StatsText(present < 2 ? STATS_TEXT_COLLECTING : STATS_TEXT_HISTORY_UNAVAILABLE));
    return true;
}

// The third instance of the storage lane pattern: one extraction lane, one
// scalar, and the shared date controls that select its daily tail or span ring.
//
// What the numbers are, exactly (mine_history.cpp is the authority):
//   lane point  = sum over the in-game day of building+0xDDC x tickScale, where
//                 +0xDDC is the game's ABSOLUTE extraction rate per workday on a
//                 mine (NOT the factory's 0..1 factor) and tickScale is the
//                 fraction of a workday that tick simulated. Modelled, not counted.
//   total       = the same integral since the mod first saw this mine in this
//                 save/epoch. Not since the mine was built.
// A day with no valid interval is absent, never plotted as zero.
bool StatsRenderDrawMineHistory(void* game, void* windowPointer,
                                 const MineRenderBuilding* building,
                                 int tooltipsEnabled, int interactionEnabled,
                                 float* newBottom)
{
    const bool full = g_statsRuntimeFeatures.fullChart != 0;
    if (!windowPointer || !newBottom || !g_printLeftUnicode ||
        (full && interactionEnabled && !game) ||
        (building && (building->dayCount < 0 ||
                      building->dayCount > MINE_HISTORY_RENDER_DAYS ||
                      building->span.count < 0 ||
                      building->span.count > MINE_HISTORY_SPAN_FRAMES ||
                      building->span.bucketWidth < 0)))
        return RejectMineChart(0x001, "arguments_or_snapshot_bounds");
    unsigned char* window = (unsigned char*)windowPointer;
    if (!StatsSampleRange(window, W_BOTTOM + sizeof(float)) ||
        !StatsSampleRange(g_exeBase + P_DPI, sizeof(float)) ||
        !StatsSampleRange(g_exeBase + P_PANEL_FONT, sizeof(void*)))
        return RejectMineChart(0x002, "window_or_layout_unreadable");
    float dpi = LayoutFloat(P_DPI);
    float bottom = *(float*)(window + W_BOTTOM);
    void* font = *(void**)(g_exeBase + P_PANEL_FONT);
    if (!_finite(dpi) || dpi < 0.25f || dpi > 8.0f || !_finite(bottom) || !font)
        return RejectMineChart(0x004, "dpi_bottom_or_font_invalid");
    const float baseX = *(float*)(window + W_X) + *(float*)(window + W_OFFX);
    float x = baseX + dpi * 30.0f;
    float y = bottom + dpi * 5.0f;
    if (!_finite(x) || !_finite(y)) return RejectMineChart(0x008, "coordinates_invalid");
    // Height preflight, before a single glyph is queued. Date controls use the
    // same 148 DPI-unit block as storage/station when interaction is armed.
    const bool controlsRequested = interactionEnabled &&
                                   g_statsRuntimeFeatures.dateControls;
    const float kMineBlockHeight = 193.0f + (controlsRequested ? 148.0f : 0.0f);
    if (full && dpi * kMineBlockHeight > 1200.0f) return RejectMineChart(0x040, "height_preflight");

    const float scrollPixels = TooltipBeginFrame(window, TT_DOMAIN_MINE,
                                                 tooltipsEnabled != 0, NULL);
    void* axisFont = AxisFontOr(font);
    wchar_t name[64] = {};
    FriendlyResourceName(building && building->resource[0] ? building->resource : "",
                         name, sizeof(name) / sizeof(name[0]));
    if (!name[0]) wcsncpy_s(name, _countof(name), StatsText(STATS_TEXT_EXTRACTION), _TRUNCATE);
    const wchar_t* flowUnit = DailyFlowUnit(building ? building->unitKind : STATS_UNIT_UNKNOWN);
    const bool compact = DrawMineSparkline(window, building, axisFont, baseX, dpi, name, flowUnit);
    if (!full)
    {
        *newBottom = bottom;
        TooltipProbe("mine", window, TT_DOMAIN_MINE, building ? building->logicalId : 0,
                     tooltipsEnabled != 0);
        TooltipEndFrame(window, dpi, font, bottom, scrollPixels);
        return compact;
    }
    const wchar_t* stockUnit = StockUnit(building ? building->unitKind : STATS_UNIT_UNKNOWN);

    if (!building || (building->dayCount < 2 && building->span.count < 2))
    {
        PanelHeading(font, x, y, dpi * 522, dpi * 25, dpi, L"Extraction");
        TooltipHitTest(TT_DOMAIN_MINE, TT_MINE_EXTRACTION, name,
                       x, y - dpi * 4.0f, x + dpi * 525.0f, y + dpi * 25.0f);
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, y + dpi * 30.0f,
                           PANEL_DATA_COLOUR, L"%ls", L"Collecting daily data...");
        float footer = y + dpi * 30.0f;
        if (building)
        {
            footer += dpi * 26.0f;
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, footer,
                               PANEL_DATA_COLOUR, L"Total extracted  %.1f %ls  (since watching)",
                               building->totalExtracted, stockUnit);
            TooltipHitTest(TT_DOMAIN_MINE, TT_MINE_TOTAL, NULL,
                           x, footer - dpi * 4.0f, x + dpi * 380.0f, footer + dpi * 22.0f);
        }
        *newBottom = footer + dpi * 34.0f;
        TooltipProbe("mine", window, TT_DOMAIN_MINE, building ? building->logicalId : 0,
                     tooltipsEnabled != 0);
        TooltipEndFrame(window, dpi, font,
                        *newBottom > bottom ? *newBottom : bottom, scrollPixels);
        bool ok = _finite(*newBottom) && *newBottom > bottom &&
                  *newBottom - bottom <= 1200.0f;
        return ok ? true : RejectMineChart(0x010, "collecting_bottom");
    }

    ChartInteractionState* state = controlsRequested
        ? FindChartInteraction(building->loadState, building->logicalId,
                               building->generation, 8) : NULL;
    if (controlsRequested && !state)
        return RejectMineChart(0x080, "interaction_state_unavailable");

    long long durableStart = -1;
    long long durableEnd = -1;
    if (building->span.count > 0)
    {
        durableStart = building->span.durableStartOrdinal;
        durableEnd = building->span.durableEndOrdinal;
    }

    // Match storage/station exactly: use the daily tail only when it contains the
    // entire selected range after clipping that selection to the durable span.
    bool useSpan = RingGoesBackFurther(building->span.count, durableStart, building->dayCount,
                                       building->days[0].year, building->days[0].day);
    if (state && building->span.count > 0 && durableStart >= 0)
    {
        long long selectionStart = durableStart;
        long long selectionEnd = durableEnd;
        ComputeDateBounds(state, durableStart, durableEnd,
                          &selectionStart, &selectionEnd);
        if (selectionStart < durableStart) selectionStart = durableStart;
        if (selectionEnd > durableEnd) selectionEnd = durableEnd;
        long long tailStart = building->dayCount > 0
            ? (long long)building->days[0].year * 365 + building->days[0].day : 0;
        long long tailEnd = building->dayCount > 0
            ? (long long)building->days[building->dayCount - 1].year * 365 +
              building->days[building->dayCount - 1].day : -1;
        useSpan = !(building->dayCount > 0 && selectionEnd >= selectionStart &&
                    selectionStart >= tailStart && selectionEnd <= tailEnd);
    }
    int frameCount = useSpan ? building->span.count : building->dayCount;
    const long long bucketWidth = useSpan ? building->span.bucketWidth : 1;
    TooltipSetRange(bucketWidth, durableStart, durableEnd);
    memset(g_mineDateFrameScratch, 0, sizeof(g_mineDateFrameScratch));
    memset(g_mineSeriesScratch, 0, sizeof(g_mineSeriesScratch));
    for (int index = 0; index < frameCount; ++index)
    {
        g_mineDateFrameScratch[index].year = useSpan
            ? building->span.buckets[index].year : building->days[index].year;
        g_mineDateFrameScratch[index].day = useSpan
            ? building->span.buckets[index].day : building->days[index].day;
        g_mineDateFrameScratch[index].lastOrdinal = useSpan
            ? building->span.buckets[index].lastOrdinal : 0;
    }

    wchar_t heading[96] = L"Extraction";
    if (useSpan && bucketWidth > 1)
        swprintf_s(heading, _countof(heading), L"Extraction - %d-day averages", (int)bucketWidth);
    PanelHeading(font, x, y, dpi * 522, dpi * 25, dpi, heading);
    TooltipHitTest(TT_DOMAIN_MINE, TT_MINE_EXTRACTION, name,
                   x, y - dpi * 4.0f, x + dpi * 525.0f, y + dpi * 25.0f);

    float controlsHeight = 0.0f;
    if (state)
        controlsHeight = DrawDateRangeControls(game, window, state,
            g_mineDateFrameScratch, frameCount, durableStart, durableEnd, axisFont,
            x, y + dpi * 28.0f, dpi);
    const StatsRenderDailyFrame* filteredFrames = g_mineDateFrameScratch;
    int filteredCount = state
        ? FilterDateRange(state, g_mineDateFrameScratch, frameCount,
                          durableStart, durableEnd, &filteredFrames)
        : frameCount;
    int firstFrame = filteredCount > 0
        ? (int)(filteredFrames - g_mineDateFrameScratch) : 0;
    frameCount = filteredCount;
    wchar_t shown[160];
    const bool wider = state && dpi * (kMineBlockHeight + 22.0f) <= 1200.0f &&
        PeriodShownIsWider(state, filteredFrames, filteredCount, bucketWidth, durableStart,
                           durableEnd, shown, sizeof(shown) / sizeof(shown[0]));

    double maximum = 0.0;
    double latest = 0.0;
    int presentCount = 0;
    for (int index = 0; index < frameCount; ++index)
    {
        int sourceIndex = firstFrame + index;
        int frameYear = 0;
        int frameDay = 0;
        double value = 0.0;
        bool present = false;
        int observedDays = 0;
        if (useSpan)
        {
            const MineSpanBucket* bucket = &building->span.buckets[sourceIndex];
            frameYear = bucket->year;
            frameDay = bucket->day;
            present = MineSpanRingValue(bucket, &value);
            observedDays = present ? bucket->observations : 0;
        }
        else
        {
            const MineRenderDay* day = &building->days[sourceIndex];
            frameYear = day->year;
            frameDay = day->day;
            present = day->extractedValid != 0;
            observedDays = present ? 1 : 0;
            value = present ? day->extracted : 0.0;
        }
        g_mineDateFrameScratch[index] = filteredFrames[index];
        RenderDay* point = &g_mineSeriesScratch[index];
        point->year = frameYear;
        point->day = frameDay;
        point->epochHash = 0;
        point->present = present ? 1 : 0;
        point->observedDays = observedDays;
        point->quantity = present ? value : 0.0;
        if (present)
        {
            latest = value;
            if (value > maximum) maximum = value;
            ++presentCount;
        }
    }

    float laneTop = y + controlsHeight + dpi * 40.0f;
    if (wider)
    {
        PrintText(axisFont, x, laneTop - dpi * 6.0f, PANEL_LABEL_COLOUR, shown);
        laneTop += dpi * 22.0f;
    }
    float graphX = x + dpi * 58.0f;
    float graphY = laneTop + dpi * 26.0f;
    float graphWidth = dpi * 464.0f;
    float graphHeight = dpi * 62.0f;
    TooltipHitTest(TT_DOMAIN_MINE, TT_MINE_EXTRACTION, name,
                   x, laneTop - dpi * 4.0f, graphX + graphWidth, graphY + graphHeight);
    TooltipHitPoint(g_mineSeriesScratch, frameCount, graphX, graphY, graphWidth, graphHeight,
                    dpi, flowUnit, 1);
    if (presentCount > 0 && bucketWidth > 1)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneTop,
                           PANEL_DATA_COLOUR, L"%ls  %.1f %ls  (latest %d-day average)",
                           name, latest, flowUnit, (int)bucketWidth);
    else if (presentCount > 0)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneTop,
                           PANEL_DATA_COLOUR, L"%ls  %.1f %ls  (latest day)",
                           name, latest, flowUnit);
    else
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, laneTop,
                           PANEL_AXIS_COLOUR, L"%ls - no complete day observed yet", name);
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, graphY,
                       PANEL_AXIS_COLOUR, L"%.0f", maximum);
    g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x,
                       graphY + graphHeight - dpi * 16.0f,
                       PANEL_AXIS_COLOUR, L"%ls", L"0");
    DrawGraphRule(graphX, graphX + graphWidth, graphY, dpi);
    DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight * 0.5f, dpi);
    DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight, dpi);
    bool drew = false;
    if (presentCount >= 2)
        drew = DrawGraphSegments(g_mineSeriesScratch, frameCount,
            graphX, graphY, graphWidth, graphHeight, dpi, 0.0, maximum,
            &kExtractionColour, 3.25f, false, 0.0f);
    if (!drew && presentCount > 0)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, graphX + dpi * 140.0f,
                           graphY + dpi * 22.0f, PANEL_AXIS_COLOUR,
                           L"%ls", L"Collecting daily data...");

    float footerY = laneTop + dpi * 112.0f;
    DrawTimeAxis(g_mineDateFrameScratch, frameCount, axisFont,
                 graphX, footerY - dpi * 24.0f, graphWidth, dpi, true);
    float totalY = footerY + dpi * 6.0f;
    if (building->firstYear > 0 || building->firstDay > 0)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, totalY,
                           PANEL_DATA_COLOUR,
                           L"Total extracted  %.1f %ls  (since year %d day %d%ls)",
                           building->totalExtracted, stockUnit,
                           building->firstYear, building->firstDay + 1,
                           building->totalPartial ? L", with gaps" : L"");
    else
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, totalY,
                           PANEL_DATA_COLOUR,
                           L"Total extracted  %.1f %ls  (since watching%ls)",
                           building->totalExtracted, stockUnit,
                           building->totalPartial ? L", with gaps" : L"");
    TooltipHitTest(TT_DOMAIN_MINE, TT_MINE_TOTAL, NULL,
                   x, totalY - dpi * 4.0f, x + dpi * 420.0f, totalY + dpi * 22.0f);

    *newBottom = totalY + dpi * 30.0f;
    TooltipProbe("mine", window, TT_DOMAIN_MINE, building->logicalId, tooltipsEnabled != 0);
    TooltipEndFrame(window, dpi, font,
                    *newBottom > bottom ? *newBottom : bottom, scrollPixels);
    bool valid = _finite(*newBottom) && *newBottom > bottom &&
                 *newBottom - bottom <= 1200.0f;
    return valid ? true : RejectMineChart(0x020, "final_bottom");
}

// --- The panel growth budget ---------------------------------------------------
// window+0x250 is NOT the panel's height. Reverse-engineering the window renderer
// (FUN_1406EFF50) pinned the actual chain: at the end of a frame the running
// bottom is latched and reset,
//     window+0x254 = window+0x250;  window+0x250 = 0;
// and the NEXT frame turns that into the height the frame is actually drawn with,
//     contentH = window+0x254 - (window+0x08 + window+0x2C);
//     window+0x624 = (contentH < window+0x628 && contentH > DPI*200) ? contentH
//                                                                   : window+0x628;
//     window+0x61C = window+0x624;
// window+0x61C is what the frame 9-patch, the scrollbar (FUN_1406ED900) and the
// scissor (C3D_PANEL2D::SetClipping @ 0x6EA3B3) all use - nothing reads +0x250 for
// geometry. So growing +0x250 only makes the frame taller until it reaches the
// per-window ceiling +0x628 (initialised to DPI*700 for mode +0x24C==2, afterwards
// whatever the user last drag-resized the window to). Anything drawn past the
// frame is scrolled off, and for window kinds that get no SetClipping it is not
// even clipped - it paints straight over the game world. That is this bug.
//
// So the hard floor is the frame's ceiling, not the screen and not our own cap:
//   window+0x08 + window+0x2C + window+0x628.
// Clamping to the live +0x61C instead would be self-defeating: +0x61C is derived
// from the previous frame's content, so it would freeze the panel at whatever
// height it already had and stop it growing at all. +0x628 is the height the frame
// is allowed to reach, so the panel still grows to its full legitimate size.
// The render resolution and the plugin's own monotonic cap bound it further.
#define P_SCREEN_HEIGHT      0x9E0370  // RESOLUTIONY, int32 render-target height
#define P_SCREEN_WIDTH       0x9E0374  // RESOLUTIONX, int32, stored just before it (0x11B93D)
#define W_OFFY_FRAME         0x2C      // frame-relative top offset (same field as W_OFFY)
#define W_CLIP_ENABLE        0x5F8     // bool; game sets it to (visibleH < contentH)
#define W_SCROLL_OFFSET      0x604     // float; -2 * scrolled pixels (0 when not scrolled)
#define W_FRAME_HEIGHT       0x61C     // height the frame/scrollbar/scissor are drawn with
#define W_FRAME_MAX          0x628     // ceiling +0x61C may grow to (drag-resizable)

// The left and right edge of the window's frame, which is centred on +0x04. A window whose frame
// pass has not run yet reads a width of 0 and gets a cautious one.
static bool WindowFrameX(unsigned char* window, float dpi, float* left, float* right)
{
    if (!StatsSampleRange(window + W_X, sizeof(float))) return false;
    const float centre = *(float*)(window + W_X);
    float width = StatsSampleRange(window + W_WIDTH, sizeof(float)) ? *(float*)(window + W_WIDTH) : 0.0f;
    if (!_finite(width) || width <= dpi * 200.0f || width >= dpi * 3000.0f) width = dpi * 600.0f;
    *left = centre - width * 0.5f;
    *right = centre + width * 0.5f;
    return _finite(*left) && _finite(*right);
}

// How wide a line of text at `x` may be. The scrollbar, DPI*20 wide, is centred DPI*29.5 inside
// the frame in mode 2 (0x72970A..0x729726, 0x723B1F..0x723BA1), and nothing is clipped sideways.
static float WindowTextRoom(unsigned char* window, float x, float dpi)
{
    float left = 0.0f, right = 0.0f;
    if (!WindowFrameX(window, dpi, &left, &right)) return dpi * 522.0f; // as wide as the charts
    const float room = right - dpi * 46.0f - x;
    return room > dpi * 200.0f ? room : dpi * 200.0f;
}

// Does the game scissor this window's content and give it a scrollbar?
// Static RE (open-window renderer FUN_1406E9A60 @ 0x6EA367 and the frame pass
// FUN_1406EFF50 @ 0x6F311A) - both the C3D_PANEL2D::SetClipping call and the
// scrollbar routine 0x6ED900 run under the identical predicate
//     (window+0x24C == 2 || window+0x34 in {0x22,0x24,0x27,0x29}) && window+0x5F8
// where +0x5F8 is written ONLY by 0x6ED840 as (visibleHeight < contentHeight).
// Clicked-building panels - every bus stop - are kind 0 but MODE 2 (the world-click
// path FUN_1406E7830 passes 2 to the window constructor FUN_1406EE180, stored at
// +0x24C), so they take the clipped path and content past the window height is
// discarded by the pixel shader and reachable with the scrollbar.
// When the predicate does NOT hold, 0x6F3289 hard-forces +0x604 = 0 and +0x5F8 = 0
// and no scissor is ever issued: anything drawn past the window height would then
// paint over the game world. Those windows must be truncated instead - fail closed.
static bool StationWindowClips(unsigned char* window)
{
    if (!StatsSampleRange(window + W_WINDOW_MODE, sizeof(int)) ||
        !StatsSampleRange(window + W_WINDOW_KIND, sizeof(int)))
        return false;
    int mode = *(volatile int*)(window + W_WINDOW_MODE);
    int kind = *(volatile int*)(window + W_WINDOW_KIND);
    return mode == 2 || kind == 0x22 || kind == 0x24 || kind == 0x27 || kind == 0x29;
}

// Pixels the game has scrolled this window's content up this frame.
// Panel builders draw in UNSCROLLED coordinates; the scroll is applied afterwards
// by the panel shader (SetClipping's third argument, window+0x604, becomes the
// `fClippAddVal` uniform, and panel+0x674C = +0x604 * 0.5 = -scrolledPixels).
// So our lanes move with the scroll for free - but a RAW screen cursor does not,
// and must be pushed back into content space before it is compared against a lane.
// That is exactly what C3D_PANEL2D::Collision does (`mouseY -= panel+0x674C`).
static float StationScrollPixels(unsigned char* window)
{
    if (!StatsSampleRange(window + W_SCROLL_OFFSET, sizeof(float))) return 0.0f;
    float raw = *(volatile float*)(window + W_SCROLL_OFFSET);   // -2 * scrolledPixels
    if (!_finite(raw) || raw >= 0.0f) return 0.0f;              // 0 = not scrolled
    float pixels = raw * -0.5f;
    if (!_finite(pixels) || pixels < 0.0f || pixels > 16384.0f) return 0.0f;
    return pixels;
}

// THE authoritative cursor->content transform, read from the live shared panel
// instead of re-derived from the window. Static evidence (C3DDLL64):
//   SetClipping  @+0xBC230: panel+0x674C = arg3 * 0.5 (0x188B8C = 0.5); when the
//                4th argument is 0 both +0x6748 and +0x674C are zeroed.
//   Collision    @+0xBC690: reads panel+0x674C (divided by the zoom at +0x673C
//                only when that zoom is > 1.0) and hit-tests with `pt.y -= it`.
// The window render passes window+0x604 as SetClipping's 3rd argument at 0x6F3337
// - but ONLY on the branch guarded by `window+0x5F8 != 0` (0x6F32D5). A window the
// game does not clip therefore keeps whatever +0x604 it last held (0x6ED840 only
// zeroes it when the content height is exactly 0, and 0x6F3289 only on the
// non-predicate path), so deriving the offset from +0x604 can shift the cursor by
// a stale scroll the shader never applied to our lanes. Reading panel+0x674C is
// immune to that: it is exactly the number the game's own hit-test uses.
// Returns the pixels to ADD to a raw screen cursor Y to reach content space.
#define PANEL2D_ZOOM      0x673C
#define PANEL2D_CLIP_ADD  0x674C
static float StationCursorScroll(unsigned char* window, int* panelOkOut)
{
    if (panelOkOut) *panelOkOut = 0;
    unsigned char* panel = g_exeBase + P_PANEL2D;
    if (StatsSampleRange(panel + PANEL2D_CLIP_ADD, sizeof(float)) &&
        StatsSampleRange(panel + PANEL2D_ZOOM, sizeof(float)))
    {
        float add = *(volatile float*)(panel + PANEL2D_CLIP_ADD);
        float zoom = *(volatile float*)(panel + PANEL2D_ZOOM);
        if (_finite(add) && _finite(zoom))
        {
            if (zoom > 1.0f) add /= zoom;               // mirrors Collision exactly
            float pixels = -add;                        // Collision does y -= add
            if (_finite(pixels) && pixels >= 0.0f && pixels <= 16384.0f)
            {
                if (panelOkOut) *panelOkOut = 1;
                return pixels;
            }
            // A positive `add` (content pushed DOWN) is not a state this panel
            // reaches for a scrolled window; treat it as "no scroll", not as a
            // reason to fall back to the field we just argued is less reliable.
            if (_finite(pixels)) { if (panelOkOut) *panelOkOut = 1; return 0.0f; }
        }
    }
    // Fallback only: the panel field was unreadable. Use the window's own scroll,
    // and only when the game actually clips this window (otherwise the shader is
    // not translating our lanes at all and neither should we translate the cursor).
    if (!StationWindowClips(window) || !StatsSampleRange(window + W_CLIP_ENABLE, 1) ||
        *(volatile unsigned char*)(window + W_CLIP_ENABLE) == 0)
        return 0.0f;
    return StationScrollPixels(window);
}

// The window's visible content band, expressed in the SAME unscrolled content
// space the lanes are drawn in - the ONLY correct vertical clamp for a tooltip.
//
// STATION_WINDOW_GEOMETRY_RE.md G1/G2, and the trap this function exists to close:
// window+0x250 is NOT a height and NOT a stable panel bottom. It is a PER-FRAME
// RUNNING CONTENT CURSOR that the frame pass FUN_1406EFF50 latches into +0x254 and
// RESETS TO 0 every pass (`mov [r14+0x254],eax` @ 0x6F26A0; `mov [r14+0x250],r13d`
// @ 0x6F26A7). A builder that does not reach its own footer write on a given pass
// (the factory's only +0x250 write is at 0x79DD87, after the record loop and the
// common footer 0x6F4A20) leaves it at 0 for that pass. The height the frame, the
// scissor and the scrollbar are actually drawn with is +0x61C (0x6EA393, 0x6F3240),
// bounded by the per-window ceiling +0x628.
//
// So: DERIVE THE BAND FROM +0x61C, NEVER FROM +0x250. A caller's own content bottom
// may only NARROW the result afterwards (see TooltipEndFrame), and only while enough
// room is left to hold a tooltip - anything else lets a reset or implausible content
// bottom collapse the clamp to ~zero height, which
// either shrinks the background box to a sliver or shoves it above the scissor top,
// where the pixel shader discards the quad while the text (queued into
// C3D_FONTMANAGER, which the scissor never sees) still prints. That is exactly the
// "tooltip shows for one frame, then only the text survives" defect.
//
// The scissor the game issues is
//   [ +0x08 + +0x2C - 10*DPI , +0x08 + +0x2C + +0x61C + 10*DPI ]  (screen space)
// so the content-space band is that shifted by the scrolled distance.
static void TooltipClampBand(unsigned char* window, float dpi, float scrollPixels,
                             float* topInOut, float* bottomInOut)
{
    if (!StatsSampleRange(window + W_OFFY_FRAME, sizeof(float)) ||
        !StatsSampleRange(window + W_Y, sizeof(float)))
        return;
    float frameTop = *(float*)(window + W_Y) + *(float*)(window + W_OFFY_FRAME);
    if (!_finite(frameTop)) return;

    // The drawn height (+0x61C), then the ceiling it is folded against (+0x628) as
    // a fallback. Never +0x250.
    float height = 0.0f;
    if (StatsSampleRange(window + W_FRAME_HEIGHT, sizeof(float)))
    {
        float candidate = *(float*)(window + W_FRAME_HEIGHT);
        if (_finite(candidate) && candidate >= dpi * 100.0f && candidate <= 16384.0f)
            height = candidate;
    }
    if (height <= 0.0f && StatsSampleRange(window + W_FRAME_MAX, sizeof(float)))
    {
        float candidate = *(float*)(window + W_FRAME_MAX);
        if (_finite(candidate) && candidate >= dpi * 100.0f && candidate <= 16384.0f)
            height = candidate;
    }
    if (height <= 0.0f) return;    // neither geometry field read plausibly: no clamp

    float top = frameTop - dpi * 10.0f + scrollPixels;
    float bottom = frameTop + height + dpi * 10.0f + scrollPixels;
    if (!_finite(top) || !_finite(bottom) || bottom - top < dpi * 60.0f) return;
    if (top < *topInOut) top = *topInOut;
    if (bottom > *bottomInOut) bottom = *bottomInOut;
    if (bottom - top < dpi * 60.0f) return;
    *topInOut = top;
    *bottomInOut = bottom;
}

// Geometry/layout tracing is per STATION, not once per process: the whole point of
// the trace is comparing panels that "should be identical but are not", so the
// first eight distinct stations each get exactly one line.
#define STATION_TRACE_SLOTS 8
static LONG g_stationTraceIds[STATION_TRACE_SLOTS];
static LONG g_stationTraceCount;

// True exactly once per distinct station id (and only while slots remain).
static bool StationTraceOnce(int logicalId)
{
    LONG count = InterlockedCompareExchange(&g_stationTraceCount, 0, 0);
    for (LONG i = 0; i < count && i < STATION_TRACE_SLOTS; ++i)
        if (InterlockedCompareExchange(&g_stationTraceIds[i], 0, 0) == (LONG)logicalId)
            return false;
    if (count >= STATION_TRACE_SLOTS) return false;
    InterlockedExchange(&g_stationTraceIds[count], (LONG)logicalId);
    InterlockedExchange(&g_stationTraceCount, count + 1);
    return true;
}

// Bottom edge of the panel frame at its full legitimate height, or false when the
// window fields do not read plausibly (then only the cap and screen bound us).
static bool StationFrameBottom(unsigned char* window, float dpi, float growBase,
                               float* frameBottomOut, float* heightOut, float* maxOut)
{
    if (!StatsSampleRange(window + W_OFFY_FRAME, sizeof(float)) ||
        !StatsSampleRange(window + W_FRAME_HEIGHT, sizeof(float)) ||
        !StatsSampleRange(window + W_FRAME_MAX, sizeof(float)))
        return false;
    float frameTop = *(float*)(window + W_Y) + *(float*)(window + W_OFFY_FRAME);
    float height = *(float*)(window + W_FRAME_HEIGHT);
    float maximum = *(float*)(window + W_FRAME_MAX);
    if (heightOut) *heightOut = height;
    if (maxOut) *maxOut = maximum;
    if (!_finite(frameTop) || !_finite(height) || !_finite(maximum)) return false;
    // The frame may already be taller than its stored ceiling mid-resize; take the
    // larger so we never shrink below what is on screen right now.
    float usable = height > maximum ? height : maximum;
    if (usable < dpi * 150.0f || usable > 16384.0f) return false;
    float frameBottom = frameTop + usable;
    // Sanity: the frame has to at least contain what the vanilla builder already
    // drew. If it does not, these are not the fields we think they are.
    if (frameBottom < growBase) return false;
    if (frameBottomOut) *frameBottomOut = frameBottom;
    return true;
}

// The hard bottom the station block may never reach. growBase is the panel's
// vanilla bottom (what the hook compares our write against).
//
// WE WERE BREAKING THE SCROLLBAR. The game decides "this window needs clipping and
// a scrollbar" with +0x5F8 = (visibleHeight < contentHeight), and it shrink-to-fits
// the window to the content whenever the content is SHORTER than the ceiling
// (+0x628, default DPI*700): 0x6F3252 does `+0x624 = +0x628; if (contentH < +0x628
// && contentH > DPI*200) +0x624 = contentH;`. Clamping our block to that same
// ceiling therefore parked every station panel at exactly "content == visible" - no
// clipping, no scrollbar, and no way to reach the lanes we had dropped. It also
// made the budget depend on +0x61C/+0x628, which differ per window instance (user
// drag-resize writes +0x628 at 0x6F091F/0x6F10D7), which is why three bus stops
// laid out three different ways.
//
// For a window the game clips, the correct budget is our FULL content: writing it
// is what MAKES contentH exceed the ceiling, which is what raises +0x5F8, which is
// what produces the scissor and the scrollbar. The only bound left is the plugin's
// own sanity cap, and it is identical for every station - so every bus stop lays
// out identically and the game scrolls whatever does not fit on screen.
static float StationMaxBottom(unsigned char* window, float growBase, float dpi)
{
    float limit = growBase + STATS_STATION_MAX_GROW;
    float floorBase = growBase + dpi * 40.0f;
    if (StationWindowClips(window))
        return _finite(limit) && limit >= floorBase ? limit : floorBase;
    // No scissor for this window kind: everything past the frame would paint over
    // the game world, so keep the old conservative frame/screen clamps.
    float frameBottom = 0.0f;
    if (StationFrameBottom(window, dpi, growBase, &frameBottom, NULL, NULL))
    {
        float frameLimit = frameBottom - dpi * 10.0f;   // stay inside the 9-patch edge
        if (frameLimit < limit) limit = frameLimit;
    }
    // The render target is the outer bound in the same pixel space (RESOLUTIONY is
    // what CreateWindowExW was given and what SetClipping is reset to).
    if (StatsSampleRange(g_exeBase + P_SCREEN_HEIGHT, sizeof(int)))
    {
        float screenHeight = (float)*(int*)(g_exeBase + P_SCREEN_HEIGHT);
        if (screenHeight > 240.0f && screenHeight < 16384.0f &&
            growBase > 0.0f && growBase < screenHeight)
        {
            float screenLimit = screenHeight - dpi * 12.0f;
            if (screenLimit < limit) limit = screenLimit;
        }
    }
    // Always leave room for the block title even on a hopeless layout; the lane
    // budget below simply resolves to zero lanes plus the truncation notice.
    float floorLimit = growBase + dpi * 40.0f;
    if (!_finite(limit) || limit < floorLimit) limit = floorLimit;
    return limit;
}

// ============================================================================
//  ONE EXPLICIT VERTICAL LAYOUT PASS FOR THE STATION BLOCK
// ============================================================================
// The whole block is laid out by a single running cursor. Nothing computes an
// absolute Y any more: every element asks StationReserve() for its OWN true height
// first, and a draw may only happen when its Reserve succeeded. Three
// consequences are structural rather than incidental:
//   * two elements can never occupy the same pixels - the cursor only moves down
//     and every claim is exclusive (kills the "+N more over the subtitle" bug);
//   * a section header can never appear without the body it promises - a section
//     claims its whole box (chrome AND lanes) in ONE Reserve, and the planner
//     only produces an expanded section when a COMPLETE lane fits;
//   * the "+N more" notice is pre-reserved out of the section budget, so it
//     always has its own row and never has to be "lifted" onto other text.
struct StationLayout
{
    float cursor;   // Y of the next unclaimed pixel
    float limit;    // hard bottom; no element may cross it
    float dpi;
};

// Claims h pixels at the cursor. On success *topOut is the element's top and the
// cursor moves past it. On failure NOTHING is claimed and the caller MUST NOT
// draw. This is the single gate every station draw passes through.
static bool StationReserve(StationLayout* layout, float h, float* topOut)
{
    if (!layout || !_finite(h) || h < 0.0f || !_finite(layout->cursor)) return false;
    float top = layout->cursor;
    float next = top + h;
    if (!_finite(next) || next > layout->limit) return false;
    if (topOut) *topOut = top;
    layout->cursor = next;
    return true;
}

// Blank spacing between elements. Claims the gap or nothing; it never draws.
static void StationReserveGap(StationLayout* layout, float h)
{
    float ignored = 0.0f;
    StationReserve(layout, h, &ignored);
}

// Everything one collapsible section needs, so a nested sub-section and a
// top-level section go through byte-for-byte the same code path.
struct StationSectionSpec
{
    const wchar_t* title;
    const wchar_t* subtitle;        // NULL/empty = none
    const wchar_t* summary[2];      // NULL/empty entries are skipped
    const int* order;               // resource indices, caller-ordered
    int count;                      // lanes the section would show when expanded
    bool isFlow;
    ChartInteractionState* state;   // collapse state (NULL = always expanded)
};

// What the planner decided for one section. The draw pass only executes this; it
// never re-decides what fits.
struct StationSectionPlan
{
    bool header;          // the header row is drawn
    bool expanded;        // the body (subtitle/summaries/lanes) is drawn
    bool forcedCollapse;  // user wants it open but no COMPLETE lane fit
    bool subtitle;
    bool summary[2];
    int  lanes;           // lanes actually drawn - always COMPLETE lanes
    int  hidden;          // lanes suppressed BY SPACE (never by a user collapse)
    float height;         // exact box height this section claims
};

// "Service history": parent chrome plus the two nested sub-groups.
struct StationFlowPlan
{
    StationSectionPlan parent;      // parent.height is the CHROME only
    StationSectionPlan delivery;
    StationSectionPlan service;
    bool  gap;                      // the sub-group gap between the two children
    int   hidden;
    float height;                   // chrome + children + gap
};

static float StationLaneSetHeight(int lanes, float dpi)
{
    return lanes > 0
        ? dpi * (STATION_H_LANE * (float)lanes + STATION_H_LANE_AXIS) : 0.0f;
}

// Header + subtitle + summary rows, i.e. everything above the first lane.
static float StationChromeHeight(const StationSectionPlan* plan, float dpi)
{
    float h = dpi * STATION_H_HEADER;
    if (plan->subtitle) h += dpi * STATION_H_SUBTITLE;
    if (plan->summary[0]) h += dpi * STATION_H_SUMMARY;
    if (plan->summary[1]) h += dpi * STATION_H_SUMMARY;
    return h;
}

// Plans one leaf section against `budget` free pixels. Guarantees:
//   count <= 0                       -> nothing at all (never an empty dropdown)
//   user-collapsed                   -> header row only, hidden = 0
//   expanded and a whole lane fits   -> header + chrome + >= 1 COMPLETE lane
//   expanded and no whole lane fits  -> collapsed header (control still usable),
//                                       every lane reported through hidden
static void PlanStationSection(const StationSectionSpec* spec, float budget, float dpi,
                               StationSectionPlan* plan)
{
    memset(plan, 0, sizeof(*plan));
    if (!spec || spec->count <= 0 || !_finite(budget)) return;
    const float headerH = dpi * STATION_H_HEADER;
    const bool collapsed = spec->state ? (spec->state->expanded == 0) : false;
    if (collapsed)
    {
        // A user collapse hides nothing BY SPACE: `hidden` stays zero, so the
        // "+N more" notice can never be blamed on a section the user closed.
        if (budget >= headerH) { plan->header = true; plan->height = headerH; }
        return;
    }
    plan->subtitle = spec->subtitle && spec->subtitle[0] ? true : false;
    plan->summary[0] = spec->summary[0] && spec->summary[0][0] ? true : false;
    plan->summary[1] = spec->summary[1] && spec->summary[1][0] ? true : false;
    const float chrome = StationChromeHeight(plan, dpi);
    if (budget >= chrome + StationLaneSetHeight(1, dpi))
    {
        int cap = spec->count < STATION_MAX_LANES ? spec->count : STATION_MAX_LANES;
        float perLane = dpi * STATION_H_LANE;
        int fits = perLane > 0.0f
            ? (int)((budget - chrome - dpi * STATION_H_LANE_AXIS) / perLane) : 0;
        int lanes = fits < cap ? fits : cap;
        if (lanes < 1) lanes = 1;             // guaranteed by the branch condition
        plan->header = true;
        plan->expanded = true;
        plan->lanes = lanes;
        plan->hidden = spec->count - lanes;
        plan->height = chrome + StationLaneSetHeight(lanes, dpi);
        return;
    }
    // No room for the header plus one COMPLETE lane. Never render an expanded but
    // empty section: fall back to the collapsed header row.
    plan->subtitle = false;
    plan->summary[0] = false;
    plan->summary[1] = false;
    if (budget >= headerH)
    {
        plan->header = true;
        plan->forcedCollapse = true;
        plan->height = headerH;
    }
    plan->hidden = spec->count;
}

// Plans "Service history": a parent collapsible whose body is two nested
// collapsible sub-groups. Same guarantees as a leaf section - if the parent
// cannot populate itself with at least one child row it is drawn collapsed.
static void PlanStationFlow(const StationSectionSpec* parent,
                            const StationSectionSpec* delivery,
                            const StationSectionSpec* service,
                            float budget, float dpi, StationFlowPlan* plan)
{
    memset(plan, 0, sizeof(*plan));
    const int childLanes = (delivery ? delivery->count : 0) + (service ? service->count : 0);
    if (!parent || childLanes <= 0 || !_finite(budget)) return;
    const float headerH = dpi * STATION_H_HEADER;
    const bool collapsed = parent->state ? (parent->state->expanded == 0) : false;
    if (collapsed)
    {
        if (budget >= headerH)
        { plan->parent.header = true; plan->parent.height = headerH; plan->height = headerH; }
        return;
    }
    plan->parent.subtitle = parent->subtitle && parent->subtitle[0] ? true : false;
    plan->parent.summary[0] = parent->summary[0] && parent->summary[0][0] ? true : false;
    plan->parent.summary[1] = parent->summary[1] && parent->summary[1][0] ? true : false;
    const float chrome = StationChromeHeight(&plan->parent, dpi);
    float used = 0.0f;
    if (budget - chrome >= headerH)
    {
        PlanStationSection(delivery, budget - chrome, dpi, &plan->delivery);
        used = plan->delivery.height;
        float gap = (plan->delivery.height > 0.0f && service && service->count > 0)
            ? dpi * STATION_H_SUBGROUP_GAP : 0.0f;
        PlanStationSection(service, budget - chrome - used - gap, dpi, &plan->service);
        // The gap is only spent when the second child actually gets a box.
        if (plan->service.height > 0.0f)
        { plan->gap = gap > 0.0f; used += gap + plan->service.height; }
    }
    if (used <= 0.0f)
    {
        // Expanded but nothing to put inside it -> collapse the parent instead.
        memset(&plan->parent, 0, sizeof(plan->parent));
        memset(&plan->delivery, 0, sizeof(plan->delivery));
        memset(&plan->service, 0, sizeof(plan->service));
        plan->gap = false;
        if (budget >= headerH)
        {
            plan->parent.header = true;
            plan->parent.forcedCollapse = true;
            plan->parent.height = headerH;
            plan->height = headerH;
        }
        plan->hidden = childLanes;
        return;
    }
    plan->parent.header = true;
    plan->parent.expanded = true;
    plan->parent.height = chrome;
    plan->height = chrome + used;
    plan->hidden = plan->delivery.hidden + plan->service.hidden;
}

// Install-time proof of the layout contract. Sweeps every collapse combination
// against every plausible budget and asserts the four invariants the owner's
// defects map onto. Reserve() enforces them at draw time regardless; this makes a
// planner regression show up as a log line instead of as a broken panel.
static bool StationLayoutSelfTest(void)
{
    ChartInteractionState waitingState = {};
    ChartInteractionState flowState = {};
    ChartInteractionState deliveryState = {};
    ChartInteractionState serviceState = {};
    static const int kWaiting[4] = { 0, 1, 2, 3 };
    // Delivered here = alightings / carried past / adjusted / travel (4 lanes);
    // Bus service = served / arrivals / gave up / fill (4 lanes).
    static const int kDelivery[4] = { 4, 5, 6, 7 };
    static const int kService[4] = { 8, 9, 10, 11 };

    StationSectionSpec waitingSpec = {};
    waitingSpec.title = L"Waiting history";
    waitingSpec.order = kWaiting; waitingSpec.count = 4; waitingSpec.state = &waitingState;
    StationSectionSpec flowSpec = {};
    flowSpec.title = L"Service history";
    flowSpec.subtitle = L"Net values are estimates";
    flowSpec.summary[0] = L"Avg travel to stop: ~1.0h (of 5h max)";
    flowSpec.summary[1] = L"Avg bus fill: 40%";
    flowSpec.count = 8; flowSpec.isFlow = true; flowSpec.state = &flowState;
    StationSectionSpec deliverySpec = {};
    deliverySpec.title = L"Delivered here";
    deliverySpec.order = kDelivery; deliverySpec.count = 4;
    deliverySpec.isFlow = true; deliverySpec.state = &deliveryState;
    StationSectionSpec serviceSpec = {};
    serviceSpec.title = L"Bus service";
    serviceSpec.order = kService; serviceSpec.count = 4;
    serviceSpec.isFlow = true; serviceSpec.state = &serviceState;

    for (float dpi = 1.0f; dpi <= 2.0f; dpi += 1.0f)
    {
        const float notice = dpi * (STATION_H_NOTICE_GAP + STATION_H_NOTICE);
        for (int mask = 0; mask < 16; ++mask)
        {
            waitingState.expanded = (mask & 1) ? 1 : 0;
            flowState.expanded = (mask & 2) ? 1 : 0;
            deliveryState.expanded = (mask & 4) ? 1 : 0;
            serviceState.expanded = (mask & 8) ? 1 : 0;
            for (int flowFirst = 0; flowFirst < 2; ++flowFirst)
                for (float total = 0.0f; total <= 4200.0f; total += 7.0f)
                {
                    StationSectionPlan waitingPlan = {};
                    StationFlowPlan flowPlan = {};
                    float reserve = 0.0f;
                    float used = 0.0f;
                    int hidden = 0;
                    for (int pass = 0; pass < 2; ++pass)
                    {
                        float budget = total - reserve;
                        memset(&waitingPlan, 0, sizeof(waitingPlan));
                        memset(&flowPlan, 0, sizeof(flowPlan));
                        if (flowFirst)
                        {
                            PlanStationFlow(&flowSpec, &deliverySpec, &serviceSpec,
                                            budget, dpi, &flowPlan);
                            float gap = flowPlan.height > 0.0f ? dpi * STATION_H_SECTION_GAP : 0.0f;
                            PlanStationSection(&waitingSpec, budget - flowPlan.height - gap,
                                               dpi, &waitingPlan);
                            used = flowPlan.height +
                                (waitingPlan.height > 0.0f ? gap + waitingPlan.height : 0.0f);
                        }
                        else
                        {
                            PlanStationSection(&waitingSpec, budget, dpi, &waitingPlan);
                            float gap = waitingPlan.height > 0.0f ? dpi * STATION_H_SECTION_GAP : 0.0f;
                            PlanStationFlow(&flowSpec, &deliverySpec, &serviceSpec,
                                            budget - waitingPlan.height - gap, dpi, &flowPlan);
                            used = waitingPlan.height +
                                (flowPlan.height > 0.0f ? gap + flowPlan.height : 0.0f);
                        }
                        hidden = waitingPlan.hidden + flowPlan.hidden;
                        if (hidden <= 0 || reserve > 0.0f) break;
                        reserve = notice;
                    }
                    // 1. nothing may be planned past the budget.
                    if (used > total + 0.01f) return false;
                    // 2. an expanded section always has at least one COMPLETE lane.
                    const StationSectionPlan* leaves[3] =
                        { &waitingPlan, &flowPlan.delivery, &flowPlan.service };
                    for (int i = 0; i < 3; ++i)
                        if (leaves[i]->expanded && leaves[i]->lanes < 1) return false;
                    // 3. an expanded parent always has a populated child.
                    if (flowPlan.parent.expanded &&
                        flowPlan.delivery.height <= 0.0f && flowPlan.service.height <= 0.0f)
                        return false;
                    // 4. a user-collapsed section never reports lanes hidden by space.
                    if (!waitingState.expanded && waitingPlan.hidden != 0) return false;
                    if (!flowState.expanded && flowPlan.hidden != 0) return false;
                    if (!deliveryState.expanded && flowPlan.delivery.hidden != 0) return false;
                    if (!serviceState.expanded && flowPlan.service.hidden != 0) return false;
                    // 5. when lanes are hidden the "+N more" row is already paid for
                    //    (unless the whole budget is smaller than that row, in which
                    //    case nothing at all is drawn and there is nothing to overlap).
                    if (hidden > 0 && total >= notice &&
                        total - used < notice - 0.01f) return false;
                    // 6. a box is only claimed by a section that draws its header.
                    for (int i = 0; i < 3; ++i)
                        if (leaves[i]->height > 0.0f && !leaves[i]->header) return false;
                }
        }
    }
    return true;
}

// The live collector caps each sample at full. Apply the same bound to
// archived readings before they reach the axis, value label or tooltip.
static double BusFillPercent(double value)
{
    return value < 0.0 ? 0.0 : value > 100.0 ? 100.0 : value;
}

// Draws exactly the `lanes` complete lanes the plan chose, inside the box the
// section already claimed. It never decides how many lanes fit, so a lane can be
// neither half-drawn nor drawn outside its box. isFlow only changes the per-lane
// value label. Cream palette, identical to the storage/factory charts.
static void DrawStationLaneSet(const StorageDrawView* view,
                               const int* order, int lanes,
                               const StatsRenderDailyFrame* filteredFrames,
                               int filteredCount, int firstDay, bool isFlow,
                               void* font, void* axisFont, float x,
                               StationLayout* box, const C3DColor* colors)
{
    const StorageRenderBuilding* building = view->building;
    if (lanes <= 0 || !box) return;
    const float dpi = box->dpi;
    const float laneHeight = dpi * STATION_H_LANE;
    float laneTop = 0.0f;
    if (!StationReserve(box, StationLaneSetHeight(lanes, dpi), &laneTop)) return;
    int visibleCount = lanes;
    for (int visible = 0; visible < visibleCount; ++visible)
    {
        int resource = order[visible];
        const StorageRenderResource* descriptor = &building->resources[resource];
        // "fill" is stored as a PERCENT (0..100): label it with a % and scale the
        // lane against a fixed 0..100 axis so the height reads as "how full".
        bool isPercent = isFlow && _stricmp(descriptor->name, STATION_FLOW_NAME_FILL) == 0;
        // "travel" is stored RAW (Person+0x70 units) and converted to HOURS here,
        // at draw time, by the same StationTravelHours() the "Avg travel to stop"
        // summary row uses - so the lane plots exactly what that row states. It is
        // an average PER WORKER for the day, not a per-day flow, so it also drops
        // the "/ day" suffix the other flow lanes carry.
        bool isHours = isFlow && _stricmp(descriptor->name, STATION_FLOW_NAME_TRAVEL) == 0;
        memset(g_stationSeriesScratch, 0, sizeof(g_stationSeriesScratch));
        double maximum = 0.0;
        double latestQuantity = 0.0;
        // presentCount stays "days actually OBSERVED". It keeps driving the lane
        // label, the axis maximum and the "no data in selected period" fallback, so
        // the continuity fill below can never invent a lane out of nothing.
        int presentCount = 0;
        int firstObserved = -1;
        for (int index = 0; index < filteredCount; ++index)
        {
            int sourceFrame = firstDay + index;
            int frameYear = 0;
            int frameDay = 0;
            StorageViewDate(view, sourceFrame, &frameYear, &frameDay);
            double stored = 0.0;
            double capacity = 0.0;
            bool present = StorageViewValue(view, sourceFrame, resource,
                                            &stored, &capacity);
            RenderDay* point = &g_stationSeriesScratch[index];
            // The hours conversion runs on the value the view returned, so a
            // binned frame converts its AVERAGE once rather than averaging
            // already-converted hours - same number either way for a linear
            // scale, and this way there is only one place the units change.
            double quantity = isHours ? StationTravelHours(stored) : isPercent ? BusFillPercent(stored) : stored;
            point->year = frameYear;
            point->day = frameDay;
            point->epochHash = 0;
            point->present = present ? 1 : 0;
            point->observedDays = present ? StorageViewDays(view, sourceFrame, resource) : 0;
            point->quantity = quantity;
            if (present)
            {
                latestQuantity = quantity;
                if (quantity > maximum) maximum = quantity;
                ++presentCount;
                if (firstObserved < 0) firstObserved = index;
            }
        }
        // --- Continuity fill (Service-history lanes only) ------------------------
        // OWNER DECISION: "the graphed line needs to be continuous, so I guess draw
        // a zero". A stored day is ABSENT whenever its series was not written for
        // that day (no observed alighter / bus visit / sample) or the day's row came
        // back partial; the renderer used to skip those points, so a quiet stop drew
        // a line full of holes. On a normally-running day with no bus service, zero
        // delivered / carried / alighted is LITERALLY TRUE, so plotting 0 is honest.
        //
        // Done at RENDER, not by writing 0 rows into the archive: the archive keeps
        // saying "not observed" rather than asserting a measured zero, the choice is
        // reversible, and it makes days ALREADY on disk render continuous - a
        // collector-side fix could only ever help future days.
        //
        // HONEST CAVEAT, the one case where the drawn 0 is genuinely false: a day the
        // collector was not WATCHING (save loaded mid-day, epoch/generation seam, the
        // feature switched off) is indistinguishable here from a day with no service,
        // and now plots as 0 instead of vanishing. The tooltips say so. Mitigations:
        // (1) nothing is filled before the FIRST observed day in the window, so a
        // series that only started being collected recently does not paint a long
        // false-zero run backwards over older history; (2) days with no stored row at
        // all are still not points, and DrawGraphSegments only joins consecutive
        // ordinals, so a real calendar gap still breaks the line rather than being
        // interpolated across.
        //
        // TRAVEL IS THE EXCEPTION. "Avg travel" is plotted in HOURS, and a day with
        // nobody delivered means "no commute was measured", NOT "the commute took 0
        // hours" - zero is not a value that metric can physically take, and a dive to
        // 0h would read as an impossibly fast commute. So the hours lane HOLDS the
        // last observed value across a gap (continuous, and never claims a faster
        // commute than was last measured) instead of being zero-filled. Every other
        // flow lane counts people/percent, where 0 is an attainable, meaningful
        // reading, so those are zero-filled.
        //
        // The WAITING lanes (workers/passengers/students/tourists) are deliberately
        // NOT filled - that is what the isFlow gate is for. They store the day's
        // time-weighted AVERAGE QUEUE LENGTH, a STOCK: an unobserved day is not
        // "nobody was waiting" (people can be standing at the stop while nothing is
        // sampling them), so drawing 0 there would assert the queue CLEARED - a
        // substantive and possibly false claim, not a harmless true zero.
        //
        // Axis safety: the fill only ever writes 0 or a value already observed in
        // this window, so `maximum` (computed above from observed days only) still
        // bounds every plotted point - no point can escape its graph box, and an
        // all-zero lane keeps hitting DrawGraphSegments' existing maximum<=minimum
        // path (flat line, no divide by zero).
        int plotCount = presentCount;
        if (isFlow && firstObserved >= 0)
        {
            double carry = 0.0;
            bool haveCarry = false;
            for (int index = firstObserved; index < filteredCount; ++index)
            {
                RenderDay* point = &g_stationSeriesScratch[index];
                if (point->present)
                {
                    haveCarry = _finite(point->quantity) != 0;
                    if (haveCarry) carry = point->quantity;
                    continue;
                }
                if (isHours)
                {
                    if (!haveCarry) continue;        // nothing measured yet to hold
                    point->quantity = carry;
                }
                else point->quantity = 0.0;          // "no service" == a true zero
                point->present = 1;
                ++plotCount;
            }
        }
        if (isPercent) maximum = 100.0;              // absolute 0-100% lane scale
        // Hours lane: scale against the despawn horizon so the axis reads "5h" and
        // matches the "(of 5h max)" framing of the summary row. Only a value that
        // somehow exceeded the horizon raises the top, so the line is never drawn
        // outside its graph box.
        if (isHours && _finite(g_despawnHours) && (double)g_despawnHours > maximum)
            maximum = (double)g_despawnHours;
        wchar_t name[64] = {};
        FriendlyResourceName(descriptor->name, name, sizeof(name) / sizeof(name[0]));
        float titleY = laneTop + laneHeight * (float)visible;
        float graphX = x + dpi * 58.0f;
        float graphY = titleY + dpi * STATION_H_LANE_LABEL;
        float graphWidth = dpi * 464.0f;
        float graphHeight = dpi * STATION_H_GRAPH;
        // Hover hit-test: cursor within this lane's label+graph rect -> record it
        // (drawn last, on top). Direct rect compare in panel-draw space.
        TooltipHitTest(TT_DOMAIN_STATION, descriptor->name, NULL,
                       x, titleY - dpi * 4.0f, graphX + graphWidth, graphY + graphHeight);
        if (presentCount > 0)
            TooltipHitPoint(g_stationSeriesScratch, filteredCount, graphX, graphY, graphWidth,
                            graphHeight, dpi, isPercent ? L"%" : isHours ? L"h" : L"", 1);
        if (presentCount > 0 && isPercent)
        {
            // Pre-format the '%' with the CRT: do not rely on the game's own
            // format parser handling "%%".
            wchar_t label[128];
            swprintf_s(label, sizeof(label) / sizeof(label[0]), L"%ls  %.0f%% full",
                       name, latestQuantity);
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, titleY,
                               PANEL_DATA_COLOUR, L"%ls", label);
        }
        else if (presentCount > 0 && isHours)
            // No "/ day": this is an average per delivered worker, not an
            // accumulating daily flow. Same 1-decimal hour format as the summary.
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, titleY,
                               PANEL_DATA_COLOUR, L"%ls  %.1fh", name, latestQuantity);
        else if (presentCount > 0)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, titleY,
                               PANEL_DATA_COLOUR,
                               isFlow ? L"%ls  %.0f / day" : L"%ls  %.0f waiting",
                               name, latestQuantity);
        else
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, titleY,
                               PANEL_AXIS_COLOUR, L"%ls - no data in selected period", name);
        if (isPercent)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, graphY,
                               PANEL_AXIS_COLOUR, L"%ls", L"100%");
        else if (isHours)
        {
            // "5h" for the usual whole-hour horizon, "5.3h" only if something
            // pushed the top off an integer. (No <math.h> here: round by cast.)
            double whole = (double)(long long)(maximum + 0.5);
            bool nearWhole = maximum - whole < 0.05 && whole - maximum < 0.05;
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, graphY,
                               PANEL_AXIS_COLOUR, nearWhole ? L"%.0fh" : L"%.1fh",
                               nearWhole ? whole : maximum);
        }
        else
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, graphY,
                               PANEL_AXIS_COLOUR, L"%.0f", maximum);
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x,
                           graphY + graphHeight - dpi * 16.0f,
                           PANEL_AXIS_COLOUR, L"%ls", L"0");
        DrawGraphRule(graphX, graphX + graphWidth, graphY, dpi);
        DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight * 0.5f, dpi);
        DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight, dpi);
        bool drew = false;
        // The cream palette has STATION_LANE_COLOURS entries and a flow section can
        // now hold more lanes than that (7 series), so wrap instead of reading past
        // the array.
        // plotCount, not presentCount: a lane with a single observed day but a
        // zero-filled tail now has a line to draw. plotCount only exceeds
        // presentCount when at least one day was observed (guard above).
        if (plotCount >= 2)
        {
            // P_GRAPH_SEGMENT centres a strip at least one pixel thick on the
            // endpoints. Even a legitimate 100% plateau otherwise crosses the rule.
            const float stroke = 3.25f;
            const float inset = isPercent ? 0.5f * (stroke * dpi < 1.0f ? 1.0f : stroke * dpi) : 0.0f;
            drew = DrawGraphSegments(g_stationSeriesScratch, filteredCount,
                graphX, graphY + inset, graphWidth, graphHeight - 2.0f * inset, dpi, 0.0, maximum,
                &colors[visible % STATION_LANE_COLOURS], stroke, false, 0.0f);
        }
        if (!drew && presentCount > 0)
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, graphX + dpi * 140.0f,
                               graphY + dpi * 22.0f, PANEL_AXIS_COLOUR,
                               L"%ls", L"Collecting daily data...");
    }
    // The shared time-axis footer sits on the LAST lane's bottom rule; the
    // STATION_H_LANE_AXIS row claimed above is what holds its date labels. There
    // is always at least one lane here, so it can never land on a section header.
    float footerY = laneTop + laneHeight * (float)visibleCount;
    if (filteredCount > 0)
        DrawTimeAxis(filteredFrames, filteredCount, axisFont,
                     x + dpi * 58.0f, footerY - dpi * STATION_H_LANE_GAP,
                     dpi * 464.0f, dpi, true);
}

// Sum a resource's present daily quantities across the filtered range. Used only
// to decide drop-off-vs-boarding lead ordering; never affects stored data.
static double SumStationSeries(const StorageDrawView* view, int resource,
                               int firstDay, int filteredCount)
{
    if (resource < 0 || resource >= view->building->resourceCount) return 0.0;
    double sum = 0.0;
    for (int index = 0; index < filteredCount; ++index)
    {
        int sourceFrame = firstDay + index;
        if (sourceFrame < 0 || sourceFrame >= view->count) continue;
        double quantity = 0.0;
        double capacity = 0.0;
        if (StorageViewValue(view, sourceFrame, resource, &quantity, &capacity) &&
            _finite(quantity) && quantity > 0.0)
            sum += quantity;
    }
    return sum;
}

// Latest present value of a named series across the filtered range (0 + found=false
// if the series is absent or has no present day). Used for the "Avg travel" line.
static double LatestNamedSeriesValue(const StorageDrawView* view, const char* name,
                                     int firstDay, int filteredCount, bool* found)
{
    const StorageRenderBuilding* building = view->building;
    if (found) *found = false;
    int resource = -1;
    for (int r = 0; r < building->resourceCount; ++r)
        if (_stricmp(building->resources[r].name, name) == 0) { resource = r; break; }
    if (resource < 0) return 0.0;
    double latest = 0.0;
    for (int index = 0; index < filteredCount; ++index)
    {
        int sourceFrame = firstDay + index;
        if (sourceFrame < 0 || sourceFrame >= view->count) continue;
        double quantity = 0.0;
        double capacity = 0.0;
        if (StorageViewValue(view, sourceFrame, resource, &quantity, &capacity) &&
            _finite(quantity))
        { latest = quantity; if (found) *found = true; }
    }
    return latest;
}

// Draws a collapsible section header (expand control + title) into its own
// reserved row and returns the title's X so the body can align under it. The
// control is drawn - and therefore polled - only when the row was claimed, so a
// click target never exists where no header is visible. A click seen here changes
// the state for the NEXT frame: the plan for this frame was fixed before any draw
// ran, which is why the layout cannot change halfway down the block.
static float DrawStationHeader(void* game, void* window, StationLayout* box,
                               ChartInteractionState* sectionState, const wchar_t* title,
                               void* font, float x, bool interactive)
{
    const float dpi = box->dpi;
    float top = 0.0f;
    if (!StationReserve(box, dpi * STATION_H_HEADER, &top)) return x;
    bool useControl = interactive && sectionState != NULL;
    if (useControl)
    {
        bool collapsed = sectionState->expanded == 0;
        bool newCollapsed = SafeDrawExpandControl(game, window, PanelExpanderX(x, dpi),
                                                  top + dpi * 10.0f, collapsed);
        if (newCollapsed != collapsed && g_host)
            g_host->log("stats station section '%ls' expanded=%d", title, newCollapsed ? 0 : 1);
        sectionState->expanded = newCollapsed ? 0 : 1;
    }
    PanelHeading(font, x, top, dpi * 522, dpi * 25, dpi, title);
    return x;
}

// Draws the subtitle and summary rows the plan approved, each into its own
// reserved row inside the section box.
static void DrawStationChrome(const StationSectionSpec* spec, const StationSectionPlan* plan,
                              StationLayout* box, void* font, void* axisFont, float titleX)
{
    const float dpi = box->dpi;
    float rowY = 0.0f;
    if (plan->subtitle && StationReserve(box, dpi * STATION_H_SUBTITLE, &rowY))
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, titleX, rowY,
                           PANEL_AXIS_COLOUR, L"%ls", spec->subtitle);
    for (int i = 0; i < 2; ++i)
        if (plan->summary[i] && StationReserve(box, dpi * STATION_H_SUMMARY, &rowY))
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, titleX, rowY,
                               PANEL_DATA_COLOUR, L"%ls", spec->summary[i]);
}

// Executes one planned section. The whole section - chrome AND lanes - is claimed
// in a SINGLE Reserve, so a header is never drawn unless the body it promises has
// already been paid for. Nothing here re-decides what fits.
static void DrawStationSection(void* game, void* window,
                               const StorageDrawView* view,
                               const StationSectionSpec* spec,
                               const StationSectionPlan* plan,
                               const StatsRenderDailyFrame* frames,
                               int filteredCount, int firstDay, void* font, void* axisFont,
                               float x, StationLayout* layout,
                               bool interactive, const C3DColor* colors)
{
    if (!spec || !plan || !plan->header || plan->height <= 0.0f) return;
    float top = 0.0f;
    if (!StationReserve(layout, plan->height, &top)) return;   // all-or-nothing claim
    StationLayout box;
    box.cursor = top;
    box.limit = top + plan->height;
    box.dpi = layout->dpi;
    float titleX = DrawStationHeader(game, window, &box, spec->state, spec->title,
                                     font, x, interactive);
    if (!plan->expanded) return;                        // collapsed: header row only
    DrawStationChrome(spec, plan, &box, font, axisFont, titleX);
    DrawStationLaneSet(view, spec->order, plan->lanes, frames, filteredCount,
                       firstDay, spec->isFlow, font, axisFont, x, &box, colors);
}

// The Service-history block. Eight flow lanes never fit next to the waiting lanes,
// so the block is a parent collapsible holding the two summary rows plus two
// NESTED collapsible sub-groups (the factory "Detailed chart" dropdown pattern the
// owner asked for), letting the user open only the half they want:
//   "Delivered here" = alightings / carried past / adjusted workers / avg travel
//   "Bus service"    = served / arrivals / gave up / bus fill
// Splitting by name preserves the caller's role-ordered sequence inside each group;
// any flow series outside the two templates lands in "Bus service" so nothing is
// dropped. The nested boxes are claimed out of the parent's own box, so a child
// can never spill past the parent and the parent can never spill past the block.
// "Carried past" belongs to the DELIVERY half: it is the other side of the
// alightings number (who stayed on rather than getting off), so it is only
// readable right next to it.
static const char* const kStationDeliveryGroup[] = {
    STATION_FLOW_NAME_ALIGHT, STATION_FLOW_NAME_CARRIED,
    STATION_FLOW_NAME_ADJUSTED, STATION_FLOW_NAME_TRAVEL };

static void DrawStationFlowSection(void* game, void* window,
                                   const StorageDrawView* view,
                                   const StationSectionSpec* parentSpec,
                                   const StationSectionSpec* deliverySpec,
                                   const StationSectionSpec* serviceSpec,
                                   const StationFlowPlan* plan,
                                   const StatsRenderDailyFrame* frames,
                                   int filteredCount, int firstDay,
                                   void* font, void* axisFont, float x,
                                   StationLayout* layout, bool interactive,
                                   const C3DColor* colors)
{
    if (!parentSpec || !plan || !plan->parent.header || plan->height <= 0.0f) return;
    float top = 0.0f;
    if (!StationReserve(layout, plan->height, &top)) return;   // all-or-nothing claim
    StationLayout box;
    box.cursor = top;
    box.limit = top + plan->height;
    box.dpi = layout->dpi;
    const float dpi = box.dpi;
    float titleX = DrawStationHeader(game, window, &box, parentSpec->state,
                                     parentSpec->title, font, x, interactive);
    if (!plan->parent.expanded) return;
    DrawStationChrome(parentSpec, &plan->parent, &box, font, axisFont, titleX);
    float subX = x + dpi * STATION_INDENT;
    DrawStationSection(game, window, view, deliverySpec, &plan->delivery, frames,
                       filteredCount, firstDay, font, axisFont, subX, &box,
                       interactive, colors);
    if (plan->gap) StationReserveGap(&box, dpi * STATION_H_SUBGROUP_GAP);
    DrawStationSection(game, window, view, serviceSpec, &plan->service, frames,
                       filteredCount, firstDay, font, axisFont, subX, &box,
                       interactive, colors);
}

// --- Hover tooltips: the shared engine used by all three panels ----------------
// Everything below is domain-agnostic except the copy tables. The station block
// was the first consumer and its behaviour is the reference; storage and factory
// call the same TooltipBeginFrame / TooltipHitTest / TooltipEndFrame trio.
struct TooltipVec3 { float x, y, z; };

// Native cursor position via GetMouseSolid (documented MSVC hidden-return ABI:
// this=RCX mouse object, result Vector3=RDX). First fault permanently disables the
// tooltip lane. Returns false unless a finite cursor is read.
static bool ReadCursorPos(float* cx, float* cy)
{
    if (InterlockedCompareExchange(&g_tooltipEnabled, 0, 0) <= 0 ||
        !g_getMouseSolid || !g_mouseObject) return false;
    TooltipVec3 v; v.x = v.y = v.z = 0.0f;
    bool ok = false;
    __try
    {
        g_getMouseSolid(g_mouseObject, &v);
        ok = _finite(v.x) && _finite(v.y);
    }
    __except (g_host->faultFilter("stats station tooltip cursor", GetExceptionInformation()))
    {
        InterlockedExchange(&g_tooltipEnabled, -1);
        ok = false;
    }
    if (ok) { *cx = v.x; *cy = v.y; }
    return ok;
}

// Editable tooltip copy, keyed by the stored series name.
//
// EVERY lane the station block can draw must have an entry here. A key with no
// entry makes DrawTooltipBox return before it draws or logs anything, which is
// indistinguishable from "hover is broken" - that is exactly how the four WAITING
// lanes (the only lanes a boarding stop shows with Service history collapsed, its
// default) looked dead while the flow lanes were fine. The probe line below
// reports have_text=0 for any key that ever falls through this table again.
// LENGTH BUDGET (owner-reported: the tooltips were too long to read). One short
// sentence saying WHAT the number is, then at most one more of caveat or what to
// do about it - aim for 100-160 characters. Brevity comes out of hedging,
// repetition and background exposition, NEVER out of a caveat that prevents a
// misreading (stock-vs-flow, modelled-not-measured, unknown-is-not-zero, the
// scaling/clamping notes). If a claim cannot be made honestly inside the budget,
// the entry stays longer.
struct TooltipEntry { const char* key; const wchar_t* text; };
static const TooltipEntry kTooltips[] = {
    // --- Waiting lanes (station_history.h: the four person categories). The
    // stored value is the day's TIME-WEIGHTED AVERAGE queue length, not a peak
    // and not a count of people served (CloseBucket: weightedQuantity/presentWeight).
    { "workers",
      L"Workers waiting here (daily average queue, not a peak). Stays high when service is "
      L"too rare or vehicles are too small." },
    { "passengers",
      L"Non-working residents waiting here (daily average queue). Stays high when lines lack "
      L"vehicle capacity." },
    { "students",
      L"Students waiting here (daily average queue). A high average can mean too few seats at "
      L"busy times." },
    { "tourists",
      L"Tourists waiting here (daily average queue). Only relevant at stops tourists use." },
    // --- Service-history (flow) lanes.
    { STATION_FLOW_NAME_ADJUSTED,
      L"Effective workers delivered per day, weighted by shift length. Longer commutes give "
      L"1x-4x shifts, capped near 1.8h of waiting and riding. No deliveries show as 0." },
    { STATION_FLOW_NAME_ALIGHT,
      L"People dropped off at this stop per day (net estimate). Shows 0 when no vehicles "
      L"served the stop or no data was recorded." },
    { STATION_FLOW_NAME_SERVED,
      L"People picked up from this stop per day (net estimate). Shows 0 when no vehicles "
      L"served the stop or no data was recorded." },
    { STATION_FLOW_NAME_ARRIVALS,
      L"People arriving to wait in this stop's queue per day. Compare with Net served and "
      L"Gave up. Missing days show as 0." },
    { STATION_FLOW_NAME_GAVEUP,
      L"People who left without boarding, usually after waiting too long (estimated from the "
      L"queue). Missing days show as 0. Add more vehicles if this stays high." },
    { STATION_FLOW_NAME_TRAVEL,
      L"Average commute (wait + ride) in hours for workers delivered here, on a 5h scale. "
      L"Holds the previous value on days with no deliveries." },
    { STATION_FLOW_NAME_FILL,
      L"Average % of bus seats filled at this stop. Near 100% means full buses - add "
      L"capacity. No observed bus shows as 0%." },
    { STATION_FLOW_NAME_CARRIED,
      L"People who stayed on board past this stop (daily total). Normal mid-route; at a "
      L"workplace, check why workers ride past. No visits show as 0." },
};

static const wchar_t* FindTooltip(const char* key)
{
    if (!key || !key[0]) return NULL;
    for (size_t i = 0; i < sizeof(kTooltips) / sizeof(kTooltips[0]); ++i)
        if (_stricmp(kTooltips[i].key, key) == 0) return kTooltips[i].text;
    return NULL;
}

// --- Warehouse + factory copy -------------------------------------------------
// These two panels have a mix of fixed elements and per-resource lanes, so an
// entry may be prefixed with the hovered resource's friendly name (`useName`).
// The name is CONCATENATED, never formatted: several of these strings contain a
// literal '%' ("100%", "95%") and must never reach a format parser.
//
// Every claim below is taken from the collector, not from the panel label:
//   * storage_history.cpp CloseBucket() divides weightedQuantity/weightedCapacity
//     by presentWeight -> the stored value is the day's TIME-WEIGHTED AVERAGE of a
//     STOCK, and `capacity` is the per-resource allocated share (record+0x8C x the
//     resource coefficient x the allocation share), averaged the same way.
//   * m1_collector.h M1Accumulate(): frame.outputs = sum(recipe rate x factor x
//     tickScale) -> a MODELLED daily total (what the sparkline plots);
//     frame.acceptedOutputs/Inputs = the game's own applied transaction amounts;
//     frame.workers = daily MEAN of the on-site Person* vector size, workersNeeded
//     is the configured requirement; frame.factor = daily MEAN of building+0xDDC;
//     frame.powerAvailability = % of observed ticks with voltage >= 0.1 (-1 =
//     unknown); frame.stock* = daily MEAN stock; inputs include direct sources.
struct TooltipTemplate { const char* key; int useName; const wchar_t* body; };

// Warehouse / storage panel.
static const TooltipTemplate kStorageTooltips[] = {
    { TT_STORAGE_TITLE, 0,
      L"Daily average stock stored here for each resource. Tracks what sat on site, not "
      L"trucks or deliveries per day." },
    { TT_STORAGE_LANE, 1,
      L" stored here (daily average stock, not daily flow). Brief spikes that arrive and "
      L"leave the same day flatten out; '/ N' and '% full' reflect allocated space." },
};

// Factory panel (the compact "Output" sparkline and the "Detailed chart" body).
static const TooltipTemplate kFactoryTooltips[] = {
    { TT_FACTORY_OUTPUT, 0,
      L"Estimated daily output of this factory's main product (up to 32 points, including "
      L"averages). Scaled to its highest point, not full capacity." },
    { TT_FACTORY_DETAILED, 0,
      L"Detailed history of actual production, input usage, staffing, output rate, power "
      L"uptime and storage. Up to 96 points. Read-only." },
    { TT_FACTORY_THROUGHPUT, 0,
      L"Actual daily output of the main product as % of full recipe rate (capped at 100%). "
      L"When low, check Workers, Inputs, Power, and Storage below." },
    { TT_FACTORY_OUTPUT_ROW, 1,
      L" actually produced at the end of the selected period. 'No data' means not observed, "
      L"not zero." },
    { TT_FACTORY_INPUT_ROW, 1,
      L" actually consumed at the end of the selected period. If low, check supplies. 'No "
      L"data' means not observed, not zero." },
    { TT_FACTORY_WORKERS, 0,
      L"Workers on site (daily average) vs. your staffing target (capped at 100%). To cover all "
      L"shifts, plan for roughly 3x as many reachable workers." },
    { TT_FACTORY_PRODUCTIVITY, 0,
      L"Daily average output rate (0-100%). Summarizes overall speed - check Workers, Inputs, "
      L"Power, and Storage lanes to find what is holding it back." },
    { TT_FACTORY_POWER, 0,
      L"Share of each day this building had power. Reports days with cuts and the worst day's "
      L"uptime; missing readings are marked unknown, never as outages." },
    { TT_FACTORY_STOCK_OUT, 1,
      L" finished stock on site (daily average, scaled to the highest stock shown). Turns red "
      L"at 95% full - export or expand storage to keep production running." },
    { TT_FACTORY_STOCK_IN, 1,
      L" input stock here and at directly connected suppliers (daily average, scaled to the "
      L"highest stock shown). Drifting toward 0 means supply is falling behind." },
};

// Mine (extraction-family) panel, slice M-1. Both entries are written against
// mine_history.cpp, not against the vanilla panel row above them:
//   * the lane point is sum(building+0xDDC x tickScale) over the in-game day,
//     where +0xDDC is the game's own ABSOLUTE extraction rate per workday and
//     tickScale is the fraction of a workday that tick simulated. That makes it
//     a MODELLED total from the game's rate, not a count of goods that left;
//   * the total is the same integral accumulated since the mod first observed
//     this mine in this save/epoch - NOT since the mine was built.
static const TooltipTemplate kMineTooltips[] = {
    { TT_MINE_EXTRACTION, 1,
      L" extracted per day (calculated from active extraction rate, not hauled away). Days "
      L"without data are skipped rather than drawn as 0." },
    { TT_MINE_TOTAL, 0,
      L"Total extracted since this plugin started watching this mine (resets on reload or "
      L"rebuild, not lifetime since construction)." },
};

// Copy that is in the string table. Looked up before the panel's own list.
struct LocalizedTooltipEntry { const char* key; StatsTextId text; };
static const LocalizedTooltipEntry kLocalizedTooltips[] = {
    { TT_HEAT_GENERATED, STATS_TEXT_HEAT_TOOLTIP_GENERATED },
    { TT_HEAT_FUEL_CONSUMED, STATS_TEXT_HEAT_TOOLTIP_FUEL_CONSUMED },
    { TT_HEAT_FUEL_STOCK, STATS_TEXT_HEAT_TOOLTIP_FUEL_STOCK },
    { TT_HEAT_WORKERS_PRESENT, STATS_TEXT_HEAT_TOOLTIP_WORKERS_PRESENT },
    { TT_HEAT_PRODUCTION_FACTOR, STATS_TEXT_HEAT_TOOLTIP_PRODUCTION_FACTOR },
    { TT_HEAT_RUNWAY, STATS_TEXT_RUNWAY_TOOLTIP },
    { TT_WATER_PROCESSED, STATS_TEXT_WATER_TOOLTIP_PROCESSED },
    { "factory.water_supply", STATS_TEXT_FACTORY_WATER_SUPPLY_TIP },
    { "factory.water_quality", STATS_TEXT_FACTORY_WATER_QUALITY_TIP },
    { TT_WATER_WORKERS, STATS_TEXT_WATER_TOOLTIP_WORKERS },
    { TT_WATER_FACTOR, STATS_TEXT_WATER_TOOLTIP_FACTOR },
    { TT_POWER_ELECTRICITY, STATS_TEXT_POWER_TOOLTIP_ELECTRICITY },
    { TT_POWER_FUEL, STATS_TEXT_POWER_TOOLTIP_FUEL },
    { TT_POWER_STOCK, STATS_TEXT_POWER_TOOLTIP_STOCK },
    { TT_POWER_STAFF, STATS_TEXT_POWER_TOOLTIP_STAFF },
    { TT_POWER_FACTOR, STATS_TEXT_POWER_TOOLTIP_FACTOR },
    { TT_SERVICE_STAFF, STATS_TEXT_SERVICE_TOOLTIP_STAFF },
    { TT_SERVICE_SPECIALISTS, STATS_TEXT_SERVICE_TOOLTIP_SPECIALISTS },
    { TT_SERVICE_SERVED, STATS_TEXT_SERVICE_TOOLTIP_SERVED },
    { TT_SERVICE_WAITING, STATS_TEXT_SERVICE_TOOLTIP_WAITING },
    { TT_SERVICE_GOODS, STATS_TEXT_SERVICE_TOOLTIP_GOODS },
    { TT_FARM_STORE, STATS_TEXT_FARM_TOOLTIP_STORE },
    { TT_FARM_FIELDS, STATS_TEXT_FARM_TOOLTIP_FIELDS },
    { TT_FARM_MACHINES, STATS_TEXT_FARM_TOOLTIP_MACHINES },
    { TT_FARM_WORKERS, STATS_TEXT_FARM_TOOLTIP_WORKERS },
    { TT_FARM_GROWTH, STATS_TEXT_FARM_TOOLTIP_GROWTH },
    { TT_OFFICE_OUT, STATS_TEXT_OFFICE_TOOLTIP_OUT },
    { TT_OFFICE_LADEN, STATS_TEXT_OFFICE_TOOLTIP_LADEN },
    { TT_OFFICE_LOAD, STATS_TEXT_OFFICE_TOOLTIP_LOAD },
    { TT_OFFICE_PARKED, STATS_TEXT_OFFICE_TOOLTIP_PARKED },
    { TT_OFFICE_GONE, STATS_TEXT_OFFICE_TOOLTIP_GONE },
    { TT_OFFICE_ANY_GONE, STATS_TEXT_OFFICE_TOOLTIP_ANY_GONE },
    { TT_TRASH_GENERATED, STATS_TEXT_STAND_TOOLTIP_GENERATED },
    { TT_TRASH_COLLECTED, STATS_TEXT_STAND_TOOLTIP_COLLECTED },
    { TT_TRASH_STORED, STATS_TEXT_STAND_TOOLTIP_STORED },
    { TT_TRASH_FULL, STATS_TEXT_STAND_TOOLTIP_FULL },
    { TT_TRASH_SOME_FULL, STATS_TEXT_STAND_TOOLTIP_SOME_FULL },
    { TT_TECHNICAL_OUT, STATS_TEXT_TECHNICAL_TOOLTIP_OUT },
    { TT_TECHNICAL_LADEN, STATS_TEXT_TECHNICAL_TOOLTIP_LADEN },
    { TT_TECHNICAL_PARKED, STATS_TEXT_TECHNICAL_TOOLTIP_PARKED },
    { TT_OFFICE_FULL, STATS_TEXT_OFFICE_TOOLTIP_FULL },
    { TT_OFFICE_PART, STATS_TEXT_OFFICE_TOOLTIP_PART },
    { TT_CONSTRUCTION_OUT, STATS_TEXT_CONSTRUCTION_TOOLTIP_OUT },
    { TT_CONSTRUCTION_LADEN, STATS_TEXT_CONSTRUCTION_TOOLTIP_LADEN },
    { TT_CONSTRUCTION_LOAD, STATS_TEXT_CONSTRUCTION_TOOLTIP_LOAD },
    { TT_CONSTRUCTION_FULL, STATS_TEXT_CONSTRUCTION_TOOLTIP_FULL },
    { TT_CONSTRUCTION_PART, STATS_TEXT_CONSTRUCTION_TOOLTIP_PART },
    { TT_CONSTRUCTION_BUSES, STATS_TEXT_CONSTRUCTION_TOOLTIP_BUSES },
    { TT_CONSTRUCTION_MECHANISMS, STATS_TEXT_CONSTRUCTION_TOOLTIP_MECHANISMS },
    { TT_RAIL_OUT, STATS_TEXT_RAIL_TOOLTIP_OUT },
    { TT_RAIL_LADEN, STATS_TEXT_RAIL_TOOLTIP_LADEN },
    { TT_RAIL_LOAD, STATS_TEXT_RAIL_TOOLTIP_LOAD },
    { TT_RAIL_FULL, STATS_TEXT_RAIL_TOOLTIP_FULL },
    { TT_RAIL_PART, STATS_TEXT_RAIL_TOOLTIP_PART },
    { TT_RAIL_PARKED, STATS_TEXT_RAIL_TOOLTIP_PARKED },
    { TT_JOBS, STATS_TEXT_JOB_TOOLTIP },
    { TT_FACTORY_LIMIT, STATS_TEXT_LIMIT_TOOLTIP },
    { TT_STORAGE_SUMMARY, STATS_TEXT_STORAGE_SUMMARY_TOOLTIP },
};

static const wchar_t* FindLocalizedTooltip(const char* key)
{
    if (!key || !key[0]) return NULL;
    for (size_t i = 0; i < sizeof(kLocalizedTooltips) / sizeof(kLocalizedTooltips[0]); ++i)
        if (_stricmp(kLocalizedTooltips[i].key, key) == 0)
            return StatsText(kLocalizedTooltips[i].text);
    return NULL;
}

// Builds a templated entry into `buffer`: friendly name (or a neutral stand-in)
// followed by the body. Concatenation only - no format parser ever sees the text.
static const wchar_t* FindTemplatedTooltip(const TooltipTemplate* table, size_t count,
                                           const char* key, const wchar_t* name,
                                           wchar_t* buffer, size_t capacity)
{
    if (!key || !key[0] || !buffer || capacity < 64) return NULL;
    for (size_t i = 0; i < count; ++i)
    {
        if (_stricmp(table[i].key, key) != 0) continue;
        if (!table[i].useName) return table[i].body;
        const wchar_t* lead = (name && name[0]) ? name : L"This resource";
        if (wcslen(lead) + wcslen(table[i].body) + 1 > capacity) return table[i].body;
        wcscpy_s(buffer, capacity, lead);
        wcscat_s(buffer, capacity, table[i].body);
        return buffer;
    }
    return NULL;
}

// A lane with no table entry must still show SOMETHING. A silent no-op is
// indistinguishable from a broken feature (it is precisely what made the waiting
// lanes look dead), so an unknown key gets a generic box naming the series - the
// missing copy then reads as missing copy, on screen, for anyone who hovers it.
// The key is echoed through an ASCII whitelist so a stray '%' or control byte in
// a future series name can never reach a text primitive.
static LONG g_tooltipFallbackLogged;
static const wchar_t* FallbackTooltip(const char* key, wchar_t* buffer, size_t capacity)
{
    if (!buffer || capacity < 64) return NULL;
    wchar_t safe[STORAGE_RESOURCE_NAME_CAPACITY];
    size_t n = 0;
    for (size_t i = 0; key && key[i] && n + 1 < sizeof(safe) / sizeof(safe[0]); ++i)
    {
        unsigned char c = (unsigned char)key[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == ' ')
            safe[n++] = (wchar_t)c;
    }
    safe[n] = 0;
    if (!n) return NULL;
    swprintf_s(buffer, capacity,
               L"Daily series \"%ls\". No description has been written for this "
               L"lane yet - the value shown is the stored per-day figure for it.",
               safe);
    if (g_host && InterlockedCompareExchange(&g_tooltipFallbackLogged, 1, 0) == 0)
        g_host->log("stats tooltip has no copy for series \"%s\" - showing the "
                    "generic fallback box", key);
    return buffer;
}

// Domain dispatch. The station path is exactly what it was (its own table, then
// the generic fallback box); storage and factory use their own tables and fall
// through to the SAME fallback, so a key with no copy is visible on screen rather
// than indistinguishable from a broken hover.
static const wchar_t* ResolveTooltipText(int domain, const char* key, const wchar_t* name,
                                         wchar_t* buffer, size_t capacity)
{
    const wchar_t* text = FindLocalizedTooltip(key);
    if (text) return text;
    if (domain == TT_DOMAIN_STORAGE)
        text = FindTemplatedTooltip(kStorageTooltips,
            sizeof(kStorageTooltips) / sizeof(kStorageTooltips[0]),
            key, name, buffer, capacity);
    else if (domain == TT_DOMAIN_FACTORY)
        text = FindTemplatedTooltip(kFactoryTooltips,
            sizeof(kFactoryTooltips) / sizeof(kFactoryTooltips[0]),
            key, name, buffer, capacity);
    else if (domain == TT_DOMAIN_MINE)
        text = FindTemplatedTooltip(kMineTooltips,
            sizeof(kMineTooltips) / sizeof(kMineTooltips[0]),
            key, name, buffer, capacity);
    else if (domain == TT_DOMAIN_STATION)
        text = FindTooltip(key);
    if (text) return text;
    return FallbackTooltip(key, buffer, capacity);
}

// Tooltip line scratch geometry. TT_LINE_CAP is deliberately generous: the box now
// wraps to whatever horizontal room the panel has (up to ~DPI*890 on a DPI*1024
// window), and a row that ran out of wchar_t used to DROP the overflowing word
// silently - a second, invisible truncation path on top of the height budget.
#define TT_LINE_CAP   160      // wchar_t per wrapped line, incl. the NUL
#define TT_MAX_LINES  32       // wrapped lines the box can hold

// A GENUINELY solid, opaque filled rectangle. DrawControlFill draws one thick line
// whose thickness antialiases/caps for a tall box, leaving translucent gaps that
// the graph/labels show through. Stacking short, overlapping horizontal segments
// guarantees full opaque coverage. Caller wraps this in its own SEH.
static void FillSolidRect(float x, float y, float w, float h, float dpi, const C3DColor* color)
{
    if (!g_drawGraphSegment || w <= 0.0f || h <= 0.0f) return;
    float sliceH = dpi * 3.0f; if (sliceH < 1.0f) sliceH = 1.0f;
    for (float sy = y; sy < y + h; sy += sliceH)
    {
        float centre = sy + sliceH * 0.5f;
        if (centre > y + h - sliceH * 0.5f) centre = y + h - sliceH * 0.5f;
        GraphSegmentCommand cmd = {};
        cmd.x0 = x;         cmd.y0 = centre;
        cmd.x1 = x + w;     cmd.y1 = centre;
        cmd.color = *color;
        cmd.thickness = sliceH + dpi * 2.0f; // overlap neighbours to erase seams
        g_drawGraphSegment(NULL, &cmd);
    }
}

// Thin rectangular border (four edges) in `color`. Caller wraps in SEH.
static void StrokeRect(float x, float y, float w, float h, float dpi, const C3DColor* color)
{
    if (!g_drawGraphSegment || w <= 0.0f || h <= 0.0f) return;
    float t = dpi * 1.5f; if (t < 1.0f) t = 1.0f;
    GraphSegmentCommand e = {};
    e.color = *color; e.thickness = t;
    e.x0 = x; e.x1 = x + w; e.y0 = e.y1 = y;               g_drawGraphSegment(NULL, &e); // top
    e.y0 = e.y1 = y + h;                                    g_drawGraphSegment(NULL, &e); // bottom
    GraphSegmentCommand v = {};
    v.color = *color; v.thickness = t;
    v.x0 = x; v.x1 = x; v.y0 = y; v.y1 = y + h;             g_drawGraphSegment(NULL, &v); // left
    v.x0 = x + w; v.x1 = x + w;                             g_drawGraphSegment(NULL, &v); // right
}

// --- Tooltip top layer --------------------------------------------------------
// Why the tooltip used to lose to the panel's own text (TOOLTIP_TOPLAYER_RE.md):
// BOTH primitives are deferred. PrintLeftUnicode only appends a record to the
// C3D_FONTMANAGER at exe+0x9E0FC0; the segment renderer only appends geometry to
// the open C3D_PANEL2D batch. The game composites with an explicit barrier
//     EndDraw -> PrintAllTexts("Basic") -> BeginDraw(NULL, false)
// run twice per window per frame (chrome->content at 0x6EA1FB, content->post at
// 0x6EB522..0x6EB54F). Both of those happen AFTER this post-hook returns, so our
// background sat in the same pre-barrier batch as the panel's text and the text
// flushed on top of it. There is no Z / layer / sort key to use instead (every 2D
// draw site hardcodes z = 0), and draw order inside the builder cannot help - two
// previous attempts proved that.
//
// The fix is to run one barrier ourselves, immediately before the tooltip box.
// That moves the compositing line: everything queued so far (all panel text) is
// composited first, our background then lands ABOVE it, and the tooltip text we
// queue afterwards is flushed by the game's own barrier at 0x6EB53D - above our
// background. This is exactly why the game's native hint at 0x6EC7B9 is topmost:
// it runs after the last window's barrier, and it too prints its text before its
// 9-patch background. PrintAllTexts always clears its queue (even when
// ReallyRender is false), so an extra flush can only split - never double-draw.
//
// WHERE THIS RUNS IN THE FRAME - the same place for every panel, proven from the
// binary. All three per-type builders are called from the one open-window renderer
// chunk 0x6EA0E3..0x6EC783, and every case ends the same way:
//     0x6EACF2  call 0x753700 (storage) ; 0x6EACF9 xor r14d,r14d ; jmp 0x6EB522
//     0x6EB14B  call 0x7D74D0 (factory) ; ...                    ; jmp 0x6EB522
//     0x6EB35D  call 0x80A180 (station) ; 0x6EB362 xor r14d,r14d ; jmp 0x6EB522
// i.e. the builder returns and control jumps STRAIGHT to Barrier #2. Nothing is
// drawn in between for any of them. A post-hook on any of those three builders
// therefore runs after that panel's build has finished and immediately before the
// game's own barrier - so "the barrier fires in the middle of the storage panel's
// build" is not a thing that can happen; storage sits at the identical point in
// the frame that station does.
//
// Returns true if the barrier ran. Caller is already inside the tooltip SEH.
static bool TooltipTopLayerBarrier(unsigned char* window, int domain)
{
    if (domain < 0 || domain >= TT_DOMAIN_COUNT) domain = TT_DOMAIN_STATION;
    if (InterlockedCompareExchange(&g_tooltipTopLayer, 0, 0) <= 0)
    {
        InterlockedIncrement(&g_ttBarrierSkipped[domain]);
        return false;
    }
    if (!window || !StatsSampleRange(window + W_MEASURE_TICKS, sizeof(int)) ||
        !StatsSampleRange(window + W_WINDOW_KIND, sizeof(int)))
    {
        InterlockedIncrement(&g_ttBarrierSkipped[domain]);
        if (InterlockedCompareExchange(&g_barrierUnreadableLogged[domain], 1, 0) == 0)
            g_host->log("stats tooltip top-layer skipped domain=%d - window measure "
                        "fields unreadable", domain);
        return false;   // fail closed: draw the old (under-text) way
    }
    // Never composite early during the game's own SetReallyRender(false) measure
    // pass; that pass exists to size the window and must stay a pure layout run.
    int ticks = *(volatile int*)(window + W_MEASURE_TICKS);
    int kind = *(volatile int*)(window + W_WINDOW_KIND);
    if (ticks != 0 && kind != 9)
    {
        InterlockedIncrement(&g_ttBarrierSkipped[domain]);
        if (InterlockedCompareExchange(&g_barrierMeasureLogged[domain], 1, 0) == 0)
            g_host->log("stats tooltip top-layer skipped on the measure pass "
                        "domain=%d (window+0x5F4=%d kind=%d)", domain, ticks, kind);
        return false;
    }

    g_panelEndDraw(g_exeBase + P_PANEL2D);
    g_printAllTexts(g_exeBase + P_FONTMANAGER, g_basicTechnique);
    g_panelBeginDraw(g_exeBase + P_PANEL2D, NULL, false);
    // BeginDraw re-uploads the stored clipping constants (panel+0x6740/+0x6744),
    // so the panel scissor survives the barrier untouched - we deliberately do not
    // call SetClipping and therefore cannot leak clipping state.
    InterlockedIncrement(&g_ttBarrierRan[domain]);
    if (InterlockedCompareExchange(&g_barrierRanLogged[domain], 1, 0) == 0)
        g_host->log("stats tooltip top-layer barrier ran domain=%d "
                    "(EndDraw/PrintAllTexts/BeginDraw)", domain);
    return true;
}

// --- Exact text measurement ---------------------------------------------------
// Latches the C3D_BITMAP_FONT vtable gate once, on the first tooltip draw (the
// panel font global is still null at install time). The exe imports only
// CreateManagedFontBitmap, so every game font is a C3D_BITMAP_FONT and slot 10 is
// CalcRectLeftUnicodeNoArg; comparing the slot against the exported address is the
// decisive check. Anything unexpected -> permanent fallback to the width estimate.
static bool TooltipMeasureArmed(void* font)
{
    LONG state = InterlockedCompareExchange(&g_tooltipMeasure, 0, 0);
    if (state != 0) return state > 0;

    bool ok = false;
    if (g_calcRectExpected && font && StatsSampleRange(font, sizeof(void*)))
    {
        void** vtable = *(void***)font;
        if (StatsSampleRange(vtable, 11 * sizeof(void*)) && vtable[10] == g_calcRectExpected)
        {
            g_calcRectNoArg = (t_CalcRectLeftUnicodeNoArg)vtable[10];
            ok = true;
        }
    }
    InterlockedExchange(&g_tooltipMeasure, ok ? 1 : -1);
    g_host->log(ok ? "stats tooltip exact sizing armed (C3D_BITMAP_FONT vtable slot 10)"
                   : "stats tooltip exact sizing unavailable - keeping the width estimate");
    return ok;
}

// Measured pixel extent of one line in the same screen space the builder draws in.
static bool MeasureLineW(void* font, const wchar_t* text, float* w, float* h)
{
    if (!g_calcRectNoArg || !font || !text) return false;
    C3DRECT r = { 0, 0, 0, 0 };
    g_calcRectNoArg(font, &r, 0.0f, 0.0f, text);
    if (r.right < r.left || r.bottom < r.top) return false;
    float mw = (float)(r.right - r.left);
    float mh = (float)(r.bottom - r.top);
    if (!_finite(mw) || !_finite(mh) || mw < 0.0f || mw > 8192.0f ||
        mh < 0.0f || mh > 1024.0f) return false;
    *w = mw; *h = mh;
    return true;
}

// Greedy word wrap by measured width. A long unbroken vehicle or building
// name may exceed both the row buffer and the panel. Split it, don't drop it.
static int WrapTooltipMeasured(const wchar_t* text, void* font, float maxWidth,
                               wchar_t out[][TT_LINE_CAP], int maxLines, float* widestOut,
                               float fallbackSize = 0.0f)
{
    const int capacity = TT_LINE_CAP - 2;   // out row is TT_LINE_CAP wchar_t incl. NUL
    int lines = 0;
    size_t i = 0;
    float widest = 0.0f;
    while (text[i] && lines < maxLines)
    {
        while (text[i] == L' ') ++i;
        if (!text[i]) break;

        wchar_t line[TT_LINE_CAP];
        int len = 0;
        float lineW = 0.0f;
        size_t committed = i;
        size_t scan = i;
        while (text[scan])
        {
            wchar_t candidate[TT_LINE_CAP];
            int cl = len;
            for (int k = 0; k < len; ++k) candidate[k] = line[k];
            size_t s = scan;
            if (text[s] == L' ')
            {
                while (text[s] == L' ') ++s;
                if (len > 0 && cl < capacity) candidate[cl++] = L' ';
            }
            if (!text[s]) break;
            if (cl == capacity) break;
            // A truncated UTF-16 name can end in a lone high surrogate just
            // after a CJK break. Don't let the pair rollback below retry it.
            if (text[s] >= 0xD800 && text[s] <= 0xDBFF &&
                (text[s + 1] < 0xDC00 || text[s + 1] > 0xDFFF))
            {
                scan = s + 1;
                continue;
            }
            do { candidate[cl++] = text[s++]; }
            while (!StatsWordBreak(text[s - 1], text[s]) && cl < capacity);
            if (len && !StatsWordBreak(text[s - 1], text[s])) break;
            if (cl && candidate[cl - 1] >= 0xD800 && candidate[cl - 1] <= 0xDBFF) { --cl; --s; }
            if (!cl) return 0;
            candidate[cl] = 0;
            float w = 0.0f, h = 0.0f;
            if (!font) w = GlyphWidth(candidate, fallbackSize);
            else if (!MeasureLineW(font, candidate, &w, &h)) return 0;
            if (w > maxWidth)
            {
                if (len) break; // try the next word on a new line
                int lo = 0, hi = cl;
                while (hi - lo > 1)
                {
                    const int mid = (lo + hi) / 2;
                    const wchar_t saved = candidate[mid];
                    candidate[mid] = 0;
                    if (!font) w = GlyphWidth(candidate, fallbackSize);
                    else if (!MeasureLineW(font, candidate, &w, &h)) return 0;
                    candidate[mid] = saved;
                    if (w > maxWidth) hi = mid;
                    else lo = mid;
                }
                if (lo && candidate[lo - 1] >= 0xD800 && candidate[lo - 1] <= 0xDBFF) --lo;
                if (!lo) return 0;
                cl = lo;
                s = scan + lo;
                candidate[cl] = 0;
                w = maxWidth;
            }

            for (int k = 0; k <= cl; ++k) line[k] = candidate[k];
            len = cl; lineW = w; scan = s; committed = s;
            if (!StatsWordBreak(text[s - 1], text[s])) break;
        }
        if (len <= 0) break;
        for (int k = 0; k <= len; ++k) out[lines][k] = line[k];
        if (lineW > widest) widest = lineW;
        ++lines;
        i = committed;
    }
    if (widestOut) *widestOut = widest;
    return lines;
}

// One tooltip line. Uses the non-varargs queue when armed so a '%' in the prose can
// never be reinterpreted; otherwise the existing L"%ls" call (also literal-safe).
static void PrintTooltipLine(void* font, float x, float y, const wchar_t* text)
{
    if (g_printLeftNoArg)
        g_printLeftNoArg(g_exeBase + P_FONTMANAGER, font, x, y, PANEL_DATA_COLOUR, text);
    else
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, y,
                           PANEL_DATA_COLOUR, L"%ls", text);
}

// Wraps the hovered point, the lane's note and the description, each from a line of its own.
// `font` for measured widths, or NULL for glyph bounds. Returns the lines, or 0 when a
// measurement failed; `widest` is always in pixels.
static int WrapTooltipBlocks(const wchar_t* text, void* font, float maxWidth, float fallbackSize,
                             wchar_t out[][TT_LINE_CAP], float* widest)
{
    static wchar_t item[768];
    const wchar_t* const blocks[] = { g_ttPoint, g_ttNote, text };
    const wchar_t* list = g_ttList;
    int lines = 0;
    *widest = 0.0f;
    for (int block = 0; block < 3 && lines < TT_MAX_LINES; ++block)
    {
        const wchar_t* words = blocks[block];
        if (block == 2 && *list) // before the description, and then that is up again
        {
            const wchar_t* end = wcschr(list, L'\n');
            const size_t length = end ? (size_t)(end - list) : wcslen(list);
            wcsncpy_s(item, sizeof(item) / sizeof(item[0]), list, length < _countof(item) ? length : _countof(item) - 1);
            list = end ? end + 1 : list + length;
            words = item;
            --block;
        }
        if (!words[0]) continue;
        float width = 0.0f;
        int added = WrapTooltipMeasured(words, font, maxWidth, out + lines,
                                        TT_MAX_LINES - lines, &width, fallbackSize);
        if (added <= 0) return 0;
        lines += added;
        if (width > *widest) *widest = width;
    }
    return lines;
}

// Floating tooltip box near the cursor, drawn LAST so it sits above the lanes.
// Opaque cream fill + border + wrapped text, fitted to the text and clamped fully
// inside the panel rect. Own SEH; guarded no-op if the graph primitive is missing.
static void DrawTooltipBox(unsigned char* window, int domain, const char* key,
                           const wchar_t* name, float cx, float cy,
                           float dpi, void* font,
                           float panelLeft, float panelY, float panelRight, float panelBottom)
{
    // Big enough for the longest templated entry (friendly name + body); the
    // render thread is the only caller and already carries the line scratch below.
    wchar_t composed[1024];
    if (domain >= 0 && domain < TT_DOMAIN_COUNT) InterlockedIncrement(&g_ttBoxes[domain]);
    const wchar_t* text = ResolveTooltipText(domain, key, name, composed,
                                             sizeof(composed) / sizeof(composed[0]));
    if (!text || !g_drawGraphSegment || !GraphGlobalsReady()) return;
    __try
    {
        const float pad = dpi * 8.0f;
        const float margin = dpi * 4.0f;
        float maxW = panelRight - panelLeft - margin * 2.0f;
        float maxH = panelBottom - panelY - margin * 2.0f;

        wchar_t lines[TT_MAX_LINES][TT_LINE_CAP];
        int n = 0;
        float lineH = dpi * 19.0f;
        float bw = 0.0f, bh = 0.0f;

        bool measured = false;
        float widest = 0.0f;
        if (TooltipMeasureArmed(font))
        {
            // Line height from the font itself, with a small leading. Needed BEFORE
            // the fit loop, which trades box WIDTH against line COUNT.
            float mw = 0.0f, mh = 0.0f;
            if (MeasureLineW(font, L"Ag", &mw, &mh) && mh > dpi * 6.0f)
                lineH = mh + dpi * 4.0f;

            // The widest the text may be drawn and still leave bw <= maxW.
            float room = maxW - pad * 2.0f - dpi * 2.0f;
            if (!_finite(room) || room < dpi * 120.0f) room = dpi * 120.0f;

            // How many lines the visible band can actually hold.
            int fitLines = TT_MAX_LINES;
            if (maxH > 0.0f && lineH > 0.0f)
            {
                float rows = (maxH - pad * 2.0f) / lineH;
                fitLines = (rows >= (float)TT_MAX_LINES) ? TT_MAX_LINES
                         : (rows < 0.0f ? 0 : (int)rows);
            }

            // THE FIT LOOP - this is what makes the box contain its text.
            // A ~DPI*300 measure reads best, but a box that DROPS LINES is strictly
            // worse than a wide one, and these panels are DPI*665..1024 across:
            // there is a lot of unused horizontal room to spend before any caveat may
            // be cut. So start comfortable and widen only as far as needed, keeping
            // the NARROWEST width that fits. Short tooltips are unaffected (they fit
            // on the first attempt); long ones get wider instead of truncated. The
            // ellipsis path below is now a genuine last resort.
            static const float kTargets[] = { 300.0f, 400.0f, 520.0f, 660.0f, 0.0f };
            const int attempts = (int)(sizeof(kTargets) / sizeof(kTargets[0]));
            for (int attempt = 0; attempt < attempts; ++attempt)
            {
                float target = kTargets[attempt] > 0.0f ? dpi * kTargets[attempt] : room;
                if (target > room) target = room;
                float w = 0.0f;
                int got = WrapTooltipBlocks(text, font, target, 0, lines, &w);
                // Measurement lost. A failed pass may already have overwritten some
                // rows, so the previous pass's line count no longer describes what
                // is in the buffer - discard it entirely and let the unarmed
                // fallback below re-wrap from scratch.
                if (got <= 0) { measured = false; n = 0; widest = 0.0f; break; }
                n = got; widest = w; measured = true;
                if (fitLines < 1 || (got < TT_MAX_LINES && got <= fitLines)) break;   // fits - keep it narrow
                if (target >= room) break;                    // no room left to widen
            }
        }
        if (measured)
        {
            bw = widest + pad * 2.0f + dpi * 2.0f;   // +2px so the glyphs clear the border
        }
        else
        {
            // In particular an unbroken run of W's can be twice as wide as
            // average prose. Use conservative glyph bounds, not a column count.
            const float size = floorf(22.0f * dpi + 0.5f);
            n = WrapTooltipBlocks(text, NULL, maxW - pad * 2.0f, size, lines, &widest);
            if (n <= 0) return;
            bw = widest + pad * 2.0f;
        }
        bh = (float)n * lineH + pad * 2.0f;
        // Drop whole lines rather than let text spill out of a clamped box.
        // After the fit loop above this only fires when the visible band is too
        // short for the text at the FULL panel width - i.e. a window squeezed
        // almost shut - not merely because the wrap was too narrow.
        if (maxH > 0.0f && bh > maxH)
        {
            int fit = (int)((maxH - pad * 2.0f) / lineH);
            if (fit < 1) return;                 // no honest way to show it
            if (fit < n)
            {
                n = fit;
                int last = (int)wcslen(lines[n - 1]);
                if (last > 3)
                    lines[n - 1][last - 3] = lines[n - 1][last - 2] =
                        lines[n - 1][last - 1] = L'.';
            }
            bh = (float)n * lineH + pad * 2.0f;
        }
        if (maxW > 0.0f && bw > maxW) bw = maxW;
        if (bw <= 0.0f || bh <= 0.0f || !_finite(bw) || !_finite(bh)) return;

        // Position below-right of the cursor; flip above / shift left on overflow.
        float bx = cx + dpi * 16.0f;
        float by = cy + dpi * 18.0f;
        if (bx + bw > panelRight - margin) bx = cx - bw - dpi * 16.0f; // left of cursor
        if (bx + bw > panelRight - margin) bx = panelRight - margin - bw;
        if (bx < panelLeft + margin) bx = panelLeft + margin;
        if (by + bh > panelBottom - margin) by = cy - bh - dpi * 14.0f; // above cursor
        if (by < panelY + margin) by = panelY + margin;

        // Composite everything queued so far, THEN draw the box: it lands above all
        // panel text. Our text is queued after and rides the game's own barrier.
        TooltipTopLayerBarrier(window, domain);
        FillSolidRect(bx, by, bw, bh, dpi, &kParchment);
        StrokeRect(bx, by, bw, bh, dpi, &kPanelBorder);
        for (int i = 0; i < n; ++i)
            PrintTooltipLine(font, bx + pad, by + pad + (float)i * lineH, lines[i]);
    }
    __except (g_host->faultFilter("stats tooltip draw", GetExceptionInformation()))
    {
        InterlockedExchange(&g_tooltipEnabled, -1);
    }
}

// --- The three shared entry points --------------------------------------------
// BeginFrame: reset the per-frame hover record and read the cursor ONCE. The
// cursor comes back in SCREEN space while every lane is positioned in the
// window's unscrolled CONTENT space, so it is pushed back through the scroll
// exactly the way C3D_PANEL2D::Collision does - otherwise hover drifts by the
// scrolled distance the moment the user scrolls the panel. Returns that scroll so
// the caller can hand it back to TooltipEndFrame for the visible-band clamp.
static float TooltipBeginFrame(unsigned char* window, int domain, bool enabled,
                               int* panelOkOut)
{
    g_ttDomain = domain;
    g_ttFrameEnabled = enabled;
    g_ttHave = false; g_ttKey[0] = 0; g_ttName[0] = 0;
    g_ttPoint[0] = g_ttNote[0] = g_ttList[0] = 0;
    TooltipSetRange(1, 0, 0);
    int panelOk = 0;
    const float scrollPixels = StationCursorScroll(window, &panelOk);
    g_frameCursorValid = enabled && ReadCursorPos(&g_frameCursorX, &g_frameCursorY);
    g_probeRawX = g_frameCursorX; g_probeRawY = g_frameCursorY;
    g_probeScroll = scrollPixels; g_probePanelOk = panelOk;
    g_probeLaneCount = 0; g_probeLaneHave = false; g_probeLaneKey[0] = 0;
    if (g_frameCursorValid) g_frameCursorY += scrollPixels;
    if (panelOkOut) *panelOkOut = panelOk;
    return scrollPixels;
}

// HitTest: one hoverable element, compared in the panel's own draw space. The
// LAST match wins, which matches how the station block already behaved.
static void TooltipHitTest(int domain, const char* key, const wchar_t* name,
                           float left, float top, float right, float bottom)
{
    if (!g_ttFrameEnabled || domain != g_ttDomain) return;
    ++g_probeLaneCount;
    if (!g_probeLaneHave)
    {
        g_probeLaneHave = true;
        g_probeLaneRect[0] = left;  g_probeLaneRect[1] = top;
        g_probeLaneRect[2] = right; g_probeLaneRect[3] = bottom;
        strncpy_s(g_probeLaneKey, sizeof(g_probeLaneKey), key ? key : "", _TRUNCATE);
    }
    if (!g_frameCursorValid ||
        g_frameCursorX < left || g_frameCursorX > right ||
        g_frameCursorY < top || g_frameCursorY > bottom) return;
    g_ttHave = true;
    g_ttPoint[0] = g_ttNote[0] = g_ttList[0] = 0; // they belonged to the lane this one covers
    strncpy_s(g_ttKey, sizeof(g_ttKey), key ? key : "", _TRUNCATE);
    if (name && name[0])
        wcsncpy_s(g_ttName, sizeof(g_ttName) / sizeof(g_ttName[0]), name, _TRUNCATE);
    else
        g_ttName[0] = 0;
}

static void TooltipSetRange(long long bucketWidth, long long first, long long last)
{
    g_ttBucketWidth = bucketWidth > 1 ? bucketWidth : 1;
    g_ttRangeFirst = first;
    g_ttRangeLast = last;
}

static void TooltipNote(const char* key, const wchar_t* text)
{
    if (g_ttFrameEnabled && g_ttHave && strcmp(g_ttKey, key) == 0)
        wcsncpy_s(g_ttNote, sizeof(g_ttNote) / sizeof(g_ttNote[0]), text, _TRUNCATE);
}

static void TooltipList(const char* key, const wchar_t* text)
{
    if (g_ttFrameEnabled && g_ttHave && text && strcmp(g_ttKey, key) == 0)
        wcsncpy_s(g_ttList, sizeof(g_ttList) / sizeof(g_ttList[0]), text, _TRUNCATE);
}

static int TooltipHitPoint(const RenderDay* points, int count, float x, float y, float width,
                           float height, float dpi, const wchar_t* unit, int decimals)
{
    if (!g_ttFrameEnabled || !g_ttHave || !g_frameCursorValid || !points || count < 1 ||
        g_frameCursorX < x - dpi * 4.0f || g_frameCursorX > x + width + dpi * 4.0f ||
        g_frameCursorY < y || g_frameCursorY > y + height) return -1;
    // Points sit where DrawGraphSegments puts them: by date, not by index.
    long long first = (long long)points[0].year * 365 + points[0].day;
    long long span = (long long)points[count - 1].year * 365 + points[count - 1].day - first;
    if (count == 1) { x += width * 0.5f; span = 1; }
    if (span <= 0) return -1;
    int nearest = 0;
    float pointX = x, distance = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        long long ordinal = (long long)points[i].year * 365 + points[i].day;
        float at = x + width * (float)(ordinal - first) / (float)span;
        float away = at > g_frameCursorX ? at - g_frameCursorX : g_frameCursorX - at;
        if (i && away >= distance) continue;
        nearest = i; pointX = at; distance = away;
    }
    const RenderDay* point = &points[nearest];
    long long from = (long long)point->year * 365 + point->day, to = from;
    if (g_ttBucketWidth > 1)
    {
        from -= from % g_ttBucketWidth;
        to = from + g_ttBucketWidth - 1;
        if (from < g_ttRangeFirst) from = g_ttRangeFirst;
        if (to > g_ttRangeLast) to = g_ttRangeLast;
        if (to < from) to = from;
    }
    wchar_t start[40], end[40], value[64];
    FormatOrdinalDate(from, start, sizeof(start) / sizeof(start[0]));
    FormatOrdinalDate(to, end, sizeof(end) / sizeof(end[0]));
    // Match the sparkline's seven significant figures, even when the caption
    // rounds to a whole percent or a tiny quantity would disappear. Keep the
    // lane's usual trailing zeros if it already conveys that value.
    wchar_t precise[32];
    swprintf_s(precise, _countof(precise), L"%.7g", point->quantity);
    const wchar_t* number = precise;
    const TextNumber normal = decimals == FINE_DECIMALS ? FineNumber(point->quantity)
                            : TextNumber(point->quantity, decimals < 0 ? 0 : decimals);
    if (decimals != SPARK_PRECISION && normal.text[0] != L'<' && normal.text[0] != L'-' &&
        wcstod(precise, NULL) == wcstod(normal.text, NULL)) number = normal.text;
    _snwprintf_s(value, _countof(value), _TRUNCATE, L"%ls%ls%ls", number, unit[0] ? L" " : L"", unit);
    const size_t capacity = sizeof(g_ttPoint) / sizeof(g_ttPoint[0]);
    wchar_t dates[88];
    if (to > from) swprintf_s(dates, sizeof(dates) / sizeof(dates[0]), L"%ls - %ls", start, end);
    if (!point->present || !point->observedDays)
        StatsFormat(g_ttPoint, capacity,
                    point->present ? STATS_TEXT_POINT_FILLED : STATS_TEXT_POINT_MISSING,
                    to > from ? dates : start, value);
    else if (to > from)
        StatsFormat(g_ttPoint, capacity, STATS_TEXT_POINT_AVERAGE, start, end, value,
                    TextNumber(point->observedDays), TextNumber((double)(to - from + 1)));
    else StatsFormat(g_ttPoint, capacity, STATS_TEXT_POINT_VALUE, start, value);
    DrawGraphMarker(pointX, y, height, dpi);
    return nearest;
}

// EndFrame: draw the hovered element's box LAST so it sits above every lane,
// clamped to the window's frame and to the part of it that is actually on screen.
//
// `contentBottom` is the caller's OWN drawn extent, or <= 0 for "I do not have one"
// (the factory panel: its only content-bottom field is window+0x250, which is a
// per-frame running cursor - see TooltipClampBand and G1/G2 in
// STATION_WINDOW_GEOMETRY_RE.md - so it passes 0 and lets the band decide).
// The clamp itself always comes from the frame geometry (+0x61C / +0x628).
static void TooltipEndFrame(unsigned char* window, float dpi, void* font,
                            float contentBottom, float scrollPixels)
{
    if (!g_ttHave || !g_frameCursorValid || !g_ttFrameEnabled || !font) return;
    if (!StatsSampleRange(window + W_X, sizeof(float)) || !StatsSampleRange(window + W_Y, sizeof(float)))
        return;
    float panelY = *(float*)(window + W_Y);
    if (!_finite(panelY)) return;
    // Sideways nothing scrolls, so frame, lanes, cursor and screen share one space.
    float panelLeft = 0.0f, panelRight = 0.0f;
    if (!WindowFrameX(window, dpi, &panelLeft, &panelRight)) return;
    if (panelLeft < 0.0f) panelLeft = 0.0f;
    if (StatsSampleRange(g_exeBase + P_SCREEN_WIDTH, sizeof(int)))
    {
        const float screenWidth = (float)*(int*)(g_exeBase + P_SCREEN_WIDTH);
        if (screenWidth > 320.0f && screenWidth < 16384.0f && panelRight > screenWidth)
            panelRight = screenWidth;
    }
    if (panelRight - panelLeft < dpi * 180.0f) return; // hardly any of the window is on screen
    if (!_finite(contentBottom) || contentBottom <= 0.0f) contentBottom = 0.0f;
    // Start from a bound that can never be degenerate: the render target, else a
    // generous default. TooltipClampBand then narrows it to the real visible band.
    //
    // SPACE MISMATCH - this is why tooltips were being CUT OFF part-way down a
    // scrolled panel. P_SCREEN_HEIGHT (RESOLUTIONY) is a SCREEN-space bound, while
    // everything else here - the lanes, the adjusted cursor, and TooltipClampBand's
    // +0x61C band - lives in the window's unscrolled CONTENT space, which is screen
    // space PLUS scrollPixels (see TooltipBeginFrame). Comparing the two directly
    // shaved exactly the scrolled distance off the bottom of the band, so the more
    // the user scrolled the fewer lines the box was allowed to keep. Measured in
    // build/tesmioloader.log (win_y=493 off_y=-298 +0x61C=757, screen 1600):
    //   scroll=0    -> band 470-551px (correct)
    //   scroll=870  -> band 546px instead of 778px  ("stats tooltip clamp domain=0")
    //   scroll~1200 -> band ~215px: only ~7 lines survive -> the ellipsis fires
    //   scroll~1385 -> band ~30px: below the dpi*60 gate, NO tooltip at all
    // and the factory "Detailed chart" lanes (the ones the owner saw truncated) only
    // exist once the panel is expanded, i.e. exactly in the scrolled regime.
    // Convert the bound into content space; never compare across spaces.
    // This can only ever LOOSEN an outer bound - TooltipClampBand's +0x61C band is
    // still the authoritative (and narrower) visible clamp, so the "box pushed above
    // the scissor, only the text survives" defect stays fixed.
    float panelBottom = panelY + dpi * 900.0f;
    if (StatsSampleRange(g_exeBase + P_SCREEN_HEIGHT, sizeof(int)))
    {
        float screenHeight = (float)*(int*)(g_exeBase + P_SCREEN_HEIGHT);
        float scrollAdjust = _finite(scrollPixels) ? scrollPixels : 0.0f;
        if (scrollAdjust < 0.0f) scrollAdjust = 0.0f;
        if (screenHeight > 240.0f && screenHeight < 16384.0f)
            panelBottom = screenHeight + scrollAdjust;
    }
    float bandTop = panelY;
    TooltipClampBand(window, dpi, scrollPixels, &bandTop, &panelBottom);
    // The caller's OWN drawn extent may then pull the bottom up, but ONLY while a
    // tooltip still fits under it. This is the rule that makes a reset, stale or
    // short content bottom harmless instead of collapse-inducing: it can never
    // shrink the clamp below a usable box, and the factory passes none at all.
    if (contentBottom > 0.0f && contentBottom < panelBottom &&
        contentBottom - bandTop >= dpi * 160.0f)
        panelBottom = contentBottom;
    // One line per domain: the exact geometry the box was clamped with, so a
    // misplaced or missing background can be diagnosed from the log instead of
    // guessed at. Deliberately reports +0x250 so its uselessness stays visible.
    if (g_host && g_ttDomain >= 0 && g_ttDomain < TT_DOMAIN_COUNT &&
        InterlockedCompareExchange(&g_clampLogged[g_ttDomain], 1, 0) == 0)
        g_host->log("stats tooltip clamp domain=%d x=(%.0f,%.0f) win_y=%.0f off_y=%.0f "
                    "frame_h(+0x61C)=%.0f frame_max(+0x628)=%.0f "
                    "content_bottom(+0x250)=%.0f scroll=%.0f band=(%.0f,%.0f)",
                    g_ttDomain, (double)panelLeft, (double)panelRight, (double)panelY,
                    StatsSampleRange(window + W_OFFY_FRAME, sizeof(float))
                        ? (double)*(float*)(window + W_OFFY_FRAME) : -1.0,
                    StatsSampleRange(window + W_FRAME_HEIGHT, sizeof(float))
                        ? (double)*(float*)(window + W_FRAME_HEIGHT) : -1.0,
                    StatsSampleRange(window + W_FRAME_MAX, sizeof(float))
                        ? (double)*(float*)(window + W_FRAME_MAX) : -1.0,
                    StatsSampleRange(window + W_BOTTOM, sizeof(float))
                        ? (double)*(float*)(window + W_BOTTOM) : -1.0,
                    (double)scrollPixels, (double)bandTop, (double)panelBottom);
    if (!_finite(panelBottom) || panelBottom - bandTop < dpi * 60.0f) return;
    DrawTooltipBox(window, g_ttDomain, g_ttKey, g_ttName[0] ? g_ttName : NULL,
                   g_frameCursorX, g_frameCursorY, dpi, font,
                   panelLeft, bandTop, panelRight, panelBottom);
}

// Probe: throttled to one line per second PER DOMAIN, and gated on that domain's
// feature flag, so it costs nothing when the feature is off and cannot flood the
// log when it is on. raw vs adj names a coordinate-space fault, scroll_px/panel_ok
// name the transform that produced it, lane0 shows what the cursor was compared
// against, and have_text separates "no element hit" from "hit an element with no
// copy" - two failures that look identical on screen.
static void TooltipProbe(const char* tag, unsigned char* window, int domain,
                         int id, bool enabled)
{
    if (!g_host || !enabled || domain < 0 || domain >= TT_DOMAIN_COUNT) return;
    ULONGLONG now = GetTickCount64();
    if (now - g_probeLastTick[domain] < 1000) return;
    g_probeLastTick[domain] = now;
    // have_text asks whether a REAL table entry exists, never counting the generic
    // fallback box - that distinction is the whole point of the field.
    bool haveText = false;
    if (g_ttHave)
    {
        wchar_t scratch[1024];
        const size_t cap = sizeof(scratch) / sizeof(scratch[0]);
        if (FindLocalizedTooltip(g_ttKey)) haveText = true;
        else if (domain == TT_DOMAIN_STORAGE)
            haveText = FindTemplatedTooltip(kStorageTooltips,
                sizeof(kStorageTooltips) / sizeof(kStorageTooltips[0]),
                g_ttKey, NULL, scratch, cap) != NULL;
        else if (domain == TT_DOMAIN_FACTORY)
            haveText = FindTemplatedTooltip(kFactoryTooltips,
                sizeof(kFactoryTooltips) / sizeof(kFactoryTooltips[0]),
                g_ttKey, NULL, scratch, cap) != NULL;
        else if (domain == TT_DOMAIN_MINE)
            haveText = FindTemplatedTooltip(kMineTooltips,
                sizeof(kMineTooltips) / sizeof(kMineTooltips[0]),
                g_ttKey, NULL, scratch, cap) != NULL;
        else if (domain == TT_DOMAIN_STATION)
            haveText = FindTooltip(g_ttKey) != NULL;
    }
    // The measure-pass fields and this domain's barrier accounting. Together with
    // hit/have_text they separate every way a tooltip can fail to appear: the panel
    // never drew (no line at all), the cursor never reached a lane (hit=0), the lane
    // has no copy (have_text=0), the box was built but the barrier refused
    // (boxes>0 ran=0 skipped>0), or everything ran and it is a layering problem
    // (boxes>0 ran>0). measure/kind is the game's own really-render predicate
    // (really = !(+0x5F4 != 0 && +0x34 != 9)) read at the moment we would composite.
    int measureTicks = window && StatsSampleRange(window + W_MEASURE_TICKS, sizeof(int))
        ? *(volatile int*)(window + W_MEASURE_TICKS) : -1;
    int windowKind = window && StatsSampleRange(window + W_WINDOW_KIND, sizeof(int))
        ? *(volatile int*)(window + W_WINDOW_KIND) : -1;
    g_host->log("stats %s tooltip hover probe id=%d cursor_ok=%d raw=(%.0f,%.0f) "
                "adj=(%.0f,%.0f) scroll_px=%.0f panel_ok=%d "
                "lane0=(%.0f,%.0f,%.0f,%.0f) lane0_key=\"%s\" lanes=%d "
                "hit=%d key=\"%s\" have_text=%d "
                "measure(+0x5F4)=%d kind(+0x34)=%d boxes=%ld barrier_ran=%ld "
                "barrier_skipped=%ld",
                tag, id, g_frameCursorValid ? 1 : 0,
                (double)g_probeRawX, (double)g_probeRawY,
                (double)g_frameCursorX, (double)g_frameCursorY,
                (double)g_probeScroll, g_probePanelOk,
                (double)g_probeLaneRect[0], (double)g_probeLaneRect[1],
                (double)g_probeLaneRect[2], (double)g_probeLaneRect[3],
                g_probeLaneHave ? g_probeLaneKey : "",
                g_probeLaneCount, g_ttHave ? 1 : 0,
                g_ttHave ? g_ttKey : "", haveText ? 1 : 0,
                measureTicks, windowKind,
                (long)InterlockedCompareExchange(&g_ttBoxes[domain], 0, 0),
                (long)InterlockedCompareExchange(&g_ttBarrierRan[domain], 0, 0),
                (long)InterlockedCompareExchange(&g_ttBarrierSkipped[domain], 0, 0));
}

bool StatsRenderDrawStationHistory(void* game, void* windowPointer,
                                   const StorageRenderBuilding* building,
                                   int interactionEnabled, float* newBottom)
{
    if (!windowPointer || !newBottom || !g_printLeftUnicode ||
        (interactionEnabled && !game) ||
        (building && (building->resourceCount < 0 ||
         building->resourceCount > STORAGE_MAX_TOTAL_ENTRIES ||
         building->dayCount < 0 || building->dayCount > STORAGE_RENDER_DAYS ||
         building->spanCount < 0 || building->spanCount > STORAGE_RENDER_SPAN_FRAMES ||
         building->spanBucketWidth < 0)))
        return RejectStationChart(0x001, "arguments_or_snapshot_bounds");
    unsigned char* window = (unsigned char*)windowPointer;
    if (!StatsSampleRange(window, W_BOTTOM + sizeof(float)) ||
        !StatsSampleRange(g_exeBase + P_DPI, sizeof(float)) ||
        !StatsSampleRange(g_exeBase + P_PANEL_FONT, sizeof(void*)))
        return RejectStationChart(0x002, "window_or_layout_unreadable");
    float dpi = LayoutFloat(P_DPI);
    float bottom = *(float*)(window + W_BOTTOM);
    void* font = *(void**)(g_exeBase + P_PANEL_FONT);
    if (!_finite(dpi) || dpi < 0.25f || dpi > 8.0f || !_finite(bottom) || !font)
        return RejectStationChart(0x004, "dpi_bottom_or_font_invalid");
    float x = *(float*)(window + W_X) + *(float*)(window + W_OFFX) + dpi * 30.0f;
    float y = bottom + dpi * 5.0f;
    if (!_finite(x) || !_finite(y)) return RejectStationChart(0x008, "coordinates_invalid");

    if (!building || building->resourceCount == 0 ||
        (building->dayCount < 2 && building->spanCount < 2))
    {
        PanelHeading(font, x, y, dpi * 522, dpi * 25, dpi, L"Station history");
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, x, y + dpi * 30.0f,
                           PANEL_DATA_COLOUR, L"%ls", L"Collecting daily data...");
        *newBottom = bottom + dpi * 64.0f;
        bool valid = _finite(*newBottom) && *newBottom > bottom &&
                     *newBottom - bottom <= STATS_STATION_MAX_GROW;
        return valid ? true : RejectStationChart(0x200, "collecting_bottom");
    }

    // Per-frame hover state: read the native cursor once; lane draws hit-test it.
    // (Shared engine - see TooltipBeginFrame for the content-space transform.)
    const float scrollPixels = TooltipBeginFrame(window, TT_DOMAIN_STATION,
        g_statsRuntimeFeatures.stationTooltips != 0, NULL);

    ChartInteractionState* state = FindChartInteraction(building->loadState,
        building->logicalId, building->generation, 3); // domain 3 = station waiting
    if (!state) return RejectStationChart(0x010, "interaction_state_unavailable");

    // Identical selection to the warehouse panel, on the identical types and the
    // identical ring - see StatsRenderDrawStorageHistory for why containment
    // (not overlap) against the selection CLIPPED to the durable span is the
    // rule. Keeping the two panels on one implementation is the point: a stop
    // and a warehouse asked for "This year" must mean the same thing by it.
    long long durableStart = -1;
    long long durableEnd = -1;
    if (building->spanCount > 0)
    {
        durableStart = building->durableStartOrdinal;
        durableEnd = building->durableEndOrdinal;
    }
    StorageDrawView view;
    view.building = building;
    view.useSpan = false;
    view.count = building->dayCount;
    view.bucketWidth = 1;
    if (building->spanCount > 0 && durableStart >= 0)
    {
        long long selectionStart = durableStart;
        long long selectionEnd = durableEnd;
        ComputeDateBounds(state, durableStart, durableEnd, &selectionStart, &selectionEnd);
        if (selectionStart < durableStart) selectionStart = durableStart;
        if (selectionEnd > durableEnd) selectionEnd = durableEnd;
        long long tailStart = building->dayCount > 0
            ? (long long)building->days[0].year * 365 + building->days[0].day : 0;
        long long tailEnd = building->dayCount > 0
            ? (long long)building->days[building->dayCount - 1].year * 365 +
              building->days[building->dayCount - 1].day : -1;
        if (!(building->dayCount > 0 && selectionEnd >= selectionStart &&
              selectionStart >= tailStart && selectionEnd <= tailEnd))
        {
            view.useSpan = true;
            view.count = building->spanCount;
            view.bucketWidth = building->spanBucketWidth;
        }
    }

    TooltipSetRange(view.bucketWidth, durableStart, durableEnd);
    memset(g_stationDateFrameScratch, 0, sizeof(g_stationDateFrameScratch));
    for (int frame = 0; frame < view.count; ++frame)
    {
        StorageViewDate(&view, frame, &g_stationDateFrameScratch[frame].year,
                        &g_stationDateFrameScratch[frame].day);
        // Stable station lineage and generation already guard entity continuity.
        g_stationDateFrameScratch[frame].epochHash = 0;
        if (view.useSpan)
            g_stationDateFrameScratch[frame].lastOrdinal = building->span[frame].lastOrdinal;
    }

    // The single hard floor for everything below: no draw in this block may reach
    // it. It folds the plugin's grow cap together with the game window's client
    // height, because the panel cannot render below the client area at all.
    float maxBottom = StationMaxBottom(window, bottom, dpi);
    if (!_finite(maxBottom) || maxBottom <= y) return RejectStationChart(0x020, "height_preflight");
    // One geometry line PER STATION: the live +0x61C / +0x628 the clamp is built on
    // plus the window kind/mode, so two bus stops that lay out differently can be
    // compared directly (an implausible read shows up as frame_ok=0).
    const bool traceStation = g_host && StationTraceOnce(building->logicalId);
    if (traceStation)
    {
        float frameBottom = 0.0f, frameHeight = 0.0f, frameMax = 0.0f;
        bool frameOk = StationFrameBottom(window, dpi, bottom, &frameBottom,
                                          &frameHeight, &frameMax);
        g_host->log("stats STATION grow budget id=%d kind=%d mode=%d clips=%d "
                    "clip_flag=%d scroll_px=%.0f dpi=%.2f "
                    "screen_h=%d panel_y=%.0f "
                    "off_y=%.0f vanilla_bottom=%.0f frame_ok=%d frame_h=%.0f "
                    "frame_max=%.0f frame_bottom=%.0f max_bottom=%.0f budget=%.0f",
                    building->logicalId,
                    StatsSampleRange(window + W_WINDOW_KIND, sizeof(int))
                        ? *(int*)(window + W_WINDOW_KIND) : -1,
                    StatsSampleRange(window + W_WINDOW_MODE, sizeof(int))
                        ? *(int*)(window + W_WINDOW_MODE) : -1,
                    StationWindowClips(window) ? 1 : 0,
                    StatsSampleRange(window + W_CLIP_ENABLE, 1)
                        ? (int)*(unsigned char*)(window + W_CLIP_ENABLE) : -1,
                    (double)StationScrollPixels(window),
                    (double)dpi,
                    StatsSampleRange(g_exeBase + P_SCREEN_HEIGHT, sizeof(int))
                        ? *(int*)(g_exeBase + P_SCREEN_HEIGHT) : 0,
                    (double)*(float*)(window + W_Y), (double)*(float*)(window + W_OFFY),
                    (double)bottom, frameOk ? 1 : 0, (double)frameHeight,
                    (double)frameMax, (double)frameBottom,
                    (double)maxBottom, (double)(maxBottom - bottom));
    }
    // THE cursor. Every element from here down claims its own height against it;
    // nothing computes an absolute Y. maxBottom is its hard limit.
    StationLayout layout;
    layout.cursor = y;
    layout.limit = maxBottom;
    layout.dpi = dpi;

    void* axisFont = AxisFontOr(font);
    float titleY = 0.0f;
    if (StationReserve(&layout, dpi * STATION_H_TITLE, &titleY))
    {
        // Carries the resolution for the same reason the warehouse title does:
        // these lanes are per-day counts, and a fortnight's average of them
        // presented without saying so reads as a single day's traffic.
        wchar_t heading[96] = L"Station history";
        if (view.useSpan && view.bucketWidth > 1)
            swprintf_s(heading, _countof(heading), L"Station history - %d-day averages", (int)view.bucketWidth);
        PanelHeading(font, x, titleY, dpi * 522, dpi * 25, dpi, heading);
    }
    // The date controls are chrome: they only get their fixed block when there is
    // still room afterwards for a section header plus one COMPLETE lane. Data wins
    // over controls, so a cramped panel can never be all controls and no chart.
    bool controlsActive = interactionEnabled && g_statsRuntimeFeatures.dateControls &&
        (building->dayCount >= 2 || view.count >= 2) &&
        layout.cursor + dpi * (STATION_H_CONTROLS + STATION_H_TITLE_GAP +
                               STATION_H_HEADER + STATION_H_LANE +
                               STATION_H_LANE_AXIS) <= layout.limit;
    if (controlsActive)
    {
        float controlsY = 0.0f;
        if (StationReserve(&layout, dpi * STATION_H_CONTROLS, &controlsY))
            DrawDateRangeControls(game, window, state, g_stationDateFrameScratch,
                                  view.count, durableStart, durableEnd,
                                  axisFont, x, controlsY, dpi);
        else
            controlsActive = false;
    }
    StationReserveGap(&layout, dpi * STATION_H_TITLE_GAP);
    const StatsRenderDailyFrame* filteredFrames = g_stationDateFrameScratch;
    const bool filtered = interactionEnabled && g_statsRuntimeFeatures.dateControls;
    int filteredCount = filtered
        ? FilterDateRange(state, g_stationDateFrameScratch, view.count,
                          durableStart, durableEnd, &filteredFrames)
        : view.count;
    wchar_t shown[160];
    float shownY = 0.0f;
    if (filtered && PeriodShownIsWider(state, filteredFrames, filteredCount, view.bucketWidth,
                                       durableStart, durableEnd, shown,
                                       sizeof(shown) / sizeof(shown[0])) &&
        layout.cursor + dpi * (22.0f + STATION_H_HEADER + STATION_H_LANE + STATION_H_LANE_AXIS) <=
            layout.limit && StationReserve(&layout, dpi * 22.0f, &shownY))
        PrintText(axisFont, x, shownY, PANEL_LABEL_COLOUR, shown);
    int firstDay = filteredCount > 0 ? (int)(filteredFrames - g_stationDateFrameScratch) : 0;

    // Cream palette, identical to the storage/factory charts.
    static const C3DColor colors[STATION_LANE_COLOURS] = {
        { 0.32f, 0.025f, 0.015f, 1.0f },
        { 0.09f, 0.24f, 0.31f, 1.0f },
        { 0.42f, 0.25f, 0.02f, 1.0f },
        { 0.18f, 0.31f, 0.13f, 1.0f },
        { 0.31f, 0.12f, 0.29f, 1.0f },
    };
    // Split the stored series into the waiting categories (workers, passengers,
    // students, tourists; STATION_PANEL_RE.md section 4.1) and the per-day FLOW
    // series (STATION_THROUGHPUT_RE.md section 6), preserving stored order within
    // each group. When no flow series are present (station_flow off, or legacy
    // archives) waitingOrder == the full resource list and the waiting section is
    // byte-for-byte unchanged.
    // Flow-series names for the section split. "adjusted" (Adjusted workers/day),
    // "travel", "fill" (Bus fill %) and "carried" (Carried past) are extra flow
    // lanes beyond the four STATION_FLOW_COUNT base series. Classification is
    // unconditional so archived days still land in Service history when the
    // feature is switched off.
    static const char* const kFlowNames[] = {
        STATION_FLOW_NAME_ARRIVALS, STATION_FLOW_NAME_SERVED,
        STATION_FLOW_NAME_GAVEUP, STATION_FLOW_NAME_ALIGHT,
        STATION_FLOW_NAME_ADJUSTED, STATION_FLOW_NAME_TRAVEL,
        STATION_FLOW_NAME_FILL, STATION_FLOW_NAME_CARRIED };
    const int kFlowNameCount = (int)(sizeof(kFlowNames) / sizeof(kFlowNames[0]));
    int waitingOrder[STORAGE_MAX_TOTAL_ENTRIES];
    int flowOrder[STORAGE_MAX_TOTAL_ENTRIES];
    int waitingCount = 0, flowCount = 0;
    for (int r = 0; r < building->resourceCount; ++r)
    {
        bool isFlow = false;
        for (int f = 0; f < kFlowNameCount; ++f)
            if (_stricmp(building->resources[r].name, kFlowNames[f]) == 0) { isFlow = true; break; }
        if (isFlow) flowOrder[flowCount++] = r;
        else waitingOrder[waitingCount++] = r;
    }

    // Decide drop-off vs boarding from the visible-period totals. A drop-off point
    // shows alightings with little/no served or waiting (the owner's factory stop
    // that "only serves arrivals" and "never has ppl waiting"): it must LEAD with
    // Net alightings, not bury it. A boarding station leads with waiting/served.
    double servedSum = 0.0, alightSum = 0.0, waitingSum = 0.0;
    for (int r = 0; r < building->resourceCount; ++r)
    {
        const char* nm = building->resources[r].name;
        if (_stricmp(nm, STATION_FLOW_NAME_SERVED) == 0)
            servedSum = SumStationSeries(&view, r, firstDay, filteredCount);
        else if (_stricmp(nm, STATION_FLOW_NAME_ALIGHT) == 0)
            alightSum = SumStationSeries(&view, r, firstDay, filteredCount);
    }
    for (int i = 0; i < waitingCount; ++i)
        waitingSum += SumStationSeries(&view, waitingOrder[i], firstDay, filteredCount);
    bool dropOff = alightSum > 0.0 && alightSum >= servedSum && alightSum >= waitingSum;

    // Order the flow lanes by station role. "Carried past" sits DIRECTLY under
    // "Net alightings" - the two are read as a pair (who got off here vs who stayed
    // on) - with "Adjusted workers" (the weighted version of alightings) next.
    // A drop-off leads with alightings; a boarding station leads with served. Names
    // absent this station are skipped; any flow series outside the template is
    // appended (safety).
    static const char* const kDropOffOrder[] = {
        STATION_FLOW_NAME_ALIGHT, STATION_FLOW_NAME_CARRIED, STATION_FLOW_NAME_ADJUSTED,
        STATION_FLOW_NAME_TRAVEL, STATION_FLOW_NAME_FILL, STATION_FLOW_NAME_ARRIVALS,
        STATION_FLOW_NAME_SERVED, STATION_FLOW_NAME_GAVEUP };
    static const char* const kBoardingOrder[] = {
        STATION_FLOW_NAME_SERVED, STATION_FLOW_NAME_ARRIVALS, STATION_FLOW_NAME_GAVEUP,
        STATION_FLOW_NAME_ALIGHT, STATION_FLOW_NAME_CARRIED, STATION_FLOW_NAME_ADJUSTED,
        STATION_FLOW_NAME_TRAVEL, STATION_FLOW_NAME_FILL };
    const int kOrderCount = (int)(sizeof(kDropOffOrder) / sizeof(kDropOffOrder[0]));
    const char* const* orderTemplate = dropOff ? kDropOffOrder : kBoardingOrder;
    int flowLed[STORAGE_MAX_TOTAL_ENTRIES];
    int flowLedCount = 0;
    for (int k = 0; k < kOrderCount; ++k)
        for (int i = 0; i < flowCount; ++i)
            if (_stricmp(building->resources[flowOrder[i]].name, orderTemplate[k]) == 0)
            { flowLed[flowLedCount++] = flowOrder[i]; break; }
    for (int i = 0; i < flowCount; ++i)
    {
        bool placed = false;
        for (int j = 0; j < flowLedCount; ++j) if (flowLed[j] == flowOrder[i]) { placed = true; break; }
        if (!placed) flowLed[flowLedCount++] = flowOrder[i];
    }

    bool interactive = interactionEnabled != 0;
    bool haveFlow = g_statsRuntimeFeatures.stationFlow && flowCount > 0;

    // Two collapsible sections (factory "Detailed chart" dropdown pattern). The
    // station's lead section defaults expanded so its key metric is never buried;
    // the secondary is a collapsible dropdown (default collapsed) so every lane
    // fits inside the panel's growth budget without the "+N not shown" truncation.
    // When interaction is off, both draw inline (always expanded) as before.
    ChartInteractionState* waitingState = FindChartInteraction(building->loadState,
        building->logicalId, building->generation, 5);            // domain 5 = waiting collapse
    ChartInteractionState* flowState = haveFlow
        ? FindChartInteraction(building->loadState, building->logicalId,
                               building->generation, 4) : NULL;    // domain 4 = flow collapse
    // Nested sub-groups inside Service history, so seven flow lanes never have to
    // be opened at once. The station's role picks which half opens by default.
    ChartInteractionState* deliveryState = haveFlow
        ? FindChartInteraction(building->loadState, building->logicalId,
                               building->generation, 6) : NULL;    // domain 6 = delivery sub-group
    ChartInteractionState* serviceState = haveFlow
        ? FindChartInteraction(building->loadState, building->logicalId,
                               building->generation, 7) : NULL;    // domain 7 = bus-service sub-group
    if (waitingState && !waitingState->defaultsApplied)
    { waitingState->expanded = dropOff ? 0 : 1; waitingState->defaultsApplied = 1; }
    if (flowState && !flowState->defaultsApplied)
    { flowState->expanded = dropOff ? 1 : 0; flowState->defaultsApplied = 1; }
    if (deliveryState && !deliveryState->defaultsApplied)
    { deliveryState->expanded = dropOff ? 1 : 0; deliveryState->defaultsApplied = 1; }
    if (serviceState && !serviceState->defaultsApplied)
    { serviceState->expanded = dropOff ? 0 : 1; serviceState->defaultsApplied = 1; }

    const wchar_t* flowSub = L"Net values are estimates";
    // "Avg travel to stop" summary from the latest 'travel' day value. Converted
    // through StationTravelHours() - the SAME helper the 'travel' lane uses - so
    // this row and the lane below it always show the same number for a day.
    wchar_t travelLine[96]; travelLine[0] = 0;
    bool haveTravel = false;
    double travelP70 = LatestNamedSeriesValue(&view, STATION_FLOW_NAME_TRAVEL,
                                              firstDay, filteredCount, &haveTravel);
    if (haveTravel && _finite(travelP70))
    {
        double hours = StationTravelHours(travelP70);
        swprintf_s(travelLine, sizeof(travelLine) / sizeof(travelLine[0]),
                   L"Avg travel to stop: ~%.1fh (of %.0fh max)", hours, (double)g_despawnHours);
    }
    const wchar_t* flowExtra = haveTravel ? travelLine : NULL;
    // "Avg bus fill" summary from the latest 'fill' day value (stored as a percent
    // 0..100). Same styling/row as the travel line, printed under it.
    wchar_t fillLine[96]; fillLine[0] = 0;
    bool haveFill = false;
    double fillPercent = LatestNamedSeriesValue(&view, STATION_FLOW_NAME_FILL,
                                                firstDay, filteredCount, &haveFill);
    if (haveFill && _finite(fillPercent))
    {
        fillPercent = BusFillPercent(fillPercent);
        swprintf_s(fillLine, sizeof(fillLine) / sizeof(fillLine[0]),
                   L"Avg bus fill: %.0f%%", fillPercent);
    }
    else haveFill = false;
    const wchar_t* flowExtra2 = haveFill ? fillLine : NULL;

    // Split the ordered flow series into the two nested sub-groups. Done HERE, up
    // front, because the planner needs both lane counts before anything is drawn.
    int deliveryOrder[STORAGE_MAX_TOTAL_ENTRIES];
    int serviceOrder[STORAGE_MAX_TOTAL_ENTRIES];
    int deliveryCount = 0, serviceCount = 0;
    const int deliveryNames = (int)(sizeof(kStationDeliveryGroup) /
                                    sizeof(kStationDeliveryGroup[0]));
    for (int i = 0; i < flowLedCount; ++i)
    {
        int resource = flowLed[i];
        if (resource < 0 || resource >= building->resourceCount) continue;
        bool delivery = false;
        for (int n = 0; n < deliveryNames; ++n)
            if (_stricmp(building->resources[resource].name, kStationDeliveryGroup[n]) == 0)
            { delivery = true; break; }
        if (delivery) deliveryOrder[deliveryCount++] = resource;
        else serviceOrder[serviceCount++] = resource;
    }

    // --- The layout specs. One description per element group; the planner turns
    // them into a plan and the draw pass executes the plan. Nothing else decides.
    // Without interaction there is no expand control, so a section must not be able
    // to sit collapsed with no way to open it: drop the states and draw expanded.
    if (!interactive)
    { waitingState = NULL; flowState = NULL; deliveryState = NULL; serviceState = NULL; }
    StationSectionSpec waitingSpec = {};
    waitingSpec.title = L"Waiting history";
    waitingSpec.order = waitingOrder;
    waitingSpec.count = waitingCount;
    waitingSpec.isFlow = false;
    waitingSpec.state = waitingState;

    StationSectionSpec flowSpec = {};
    flowSpec.title = L"Service history";
    flowSpec.subtitle = flowSub;
    flowSpec.summary[0] = flowExtra;
    flowSpec.summary[1] = flowExtra2;
    flowSpec.order = flowLed;
    flowSpec.count = flowLedCount;
    flowSpec.isFlow = true;
    flowSpec.state = flowState;

    StationSectionSpec deliverySpec = {};
    deliverySpec.title = L"Delivered here";
    deliverySpec.order = deliveryOrder;
    deliverySpec.count = deliveryCount;
    deliverySpec.isFlow = true;
    deliverySpec.state = deliveryState;

    StationSectionSpec serviceSpec = {};
    serviceSpec.title = L"Bus service";
    serviceSpec.order = serviceOrder;
    serviceSpec.count = serviceCount;
    serviceSpec.isFlow = true;
    serviceSpec.state = serviceState;

    const bool flowFirst = dropOff && haveFlow;   // drop-off leads with Net alightings
    const bool drawFlow = haveFlow && flowLedCount > 0;

    // --- PLAN. Twice at most: the first pass tells us whether anything has to be
    // truncated, and if so the second pass runs against a budget with the "+N more"
    // row already carved out. Shrinking a budget can only ever hide MORE lanes, so
    // the second pass is stable - it can never decide the notice was unnecessary.
    // This is what makes the notice impossible to overlap: its row is bought before
    // any section is allowed to spend the space.
    const float noticeBlock = dpi * (STATION_H_NOTICE_GAP + STATION_H_NOTICE);
    StationSectionPlan waitingPlan;
    StationFlowPlan flowPlan;
    int hiddenLanes = 0;
    bool sectionGap = false;
    float reserveForNotice = 0.0f;
    for (int pass = 0; pass < 2; ++pass)
    {
        float budget = layout.limit - layout.cursor - reserveForNotice;
        memset(&waitingPlan, 0, sizeof(waitingPlan));
        memset(&flowPlan, 0, sizeof(flowPlan));
        sectionGap = false;
        if (flowFirst)
        {
            PlanStationFlow(&flowSpec, &deliverySpec, &serviceSpec, budget, dpi, &flowPlan);
            float used = flowPlan.height;
            float gap = (used > 0.0f && waitingCount > 0) ? dpi * STATION_H_SECTION_GAP : 0.0f;
            PlanStationSection(&waitingSpec, budget - used - gap, dpi, &waitingPlan);
            if (waitingPlan.height > 0.0f) sectionGap = gap > 0.0f;
        }
        else
        {
            PlanStationSection(&waitingSpec, budget, dpi, &waitingPlan);
            float used = waitingPlan.height;
            float gap = (used > 0.0f && drawFlow) ? dpi * STATION_H_SECTION_GAP : 0.0f;
            if (drawFlow)
                PlanStationFlow(&flowSpec, &deliverySpec, &serviceSpec,
                                budget - used - gap, dpi, &flowPlan);
            if (flowPlan.height > 0.0f) sectionGap = gap > 0.0f;
        }
        hiddenLanes = waitingPlan.hidden + flowPlan.hidden;
        if (hiddenLanes <= 0 || reserveForNotice > 0.0f) break;
        reserveForNotice = noticeBlock;   // re-plan with the notice row paid for
    }

    // --- DRAW. Every element below claims its planned box through StationReserve(); a
    // draw that cannot claim its box simply does not happen.
    if (flowFirst)
    {
        DrawStationFlowSection(game, window, &view, &flowSpec, &deliverySpec,
                               &serviceSpec, &flowPlan, filteredFrames, filteredCount,
                               firstDay, font, axisFont, x, &layout, interactive, colors);
        if (sectionGap) StationReserveGap(&layout, dpi * STATION_H_SECTION_GAP);
        DrawStationSection(game, window, &view, &waitingSpec, &waitingPlan,
                           filteredFrames, filteredCount, firstDay, font, axisFont,
                           x, &layout, interactive, colors);
    }
    else
    {
        DrawStationSection(game, window, &view, &waitingSpec, &waitingPlan,
                           filteredFrames, filteredCount, firstDay, font, axisFont,
                           x, &layout, interactive, colors);
        if (sectionGap) StationReserveGap(&layout, dpi * STATION_H_SECTION_GAP);
        if (drawFlow)
            DrawStationFlowSection(game, window, &view, &flowSpec, &deliverySpec,
                                   &serviceSpec, &flowPlan, filteredFrames, filteredCount,
                                   firstDay, font, axisFont, x, &layout, interactive, colors);
    }

    // Nothing is dropped silently: one compact line reports every lane the height
    // budget refused. It only ever appears for lanes hidden BY SPACE - a section
    // the USER collapsed contributes nothing to hiddenLanes - and it draws into its
    // own reserved row at the running cursor, so it can never land on other text.
    if (hiddenLanes > 0)
    {
        float noticeY = 0.0f;
        StationReserveGap(&layout, dpi * STATION_H_NOTICE_GAP);
        if (StationReserve(&layout, dpi * STATION_H_NOTICE, &noticeY))
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, axisFont, x, noticeY,
                               PANEL_AXIS_COLOUR,
                               L"+%d more - not enough room (collapse a section)",
                               hiddenLanes);
    }
    float sectionBottom = layout.cursor + dpi * STATION_H_BLOCK_PAD;
    if (sectionBottom > maxBottom) sectionBottom = maxBottom;
    if (!_finite(sectionBottom) || sectionBottom <= bottom)
        sectionBottom = bottom + dpi * STATION_H_TITLE;

    // One-shot layout trace. Everything the planner decided, so a wrong-looking
    // panel can be diagnosed from the log without guessing at pixels.
    if (traceStation)
        g_host->log("stats STATION layout id=%d controls=%d notice_reserve=%.0f "
                    "waiting[hdr=%d exp=%d forced=%d lanes=%d/%d hid=%d h=%.0f] "
                    "service[hdr=%d exp=%d forced=%d h=%.0f] "
                    "delivered[hdr=%d exp=%d forced=%d lanes=%d/%d hid=%d] "
                    "bus[hdr=%d exp=%d forced=%d lanes=%d/%d hid=%d] "
                    "hidden=%d cursor=%.0f limit=%.0f bottom=%.0f",
                    building->logicalId, controlsActive ? 1 : 0, (double)reserveForNotice,
                    waitingPlan.header, waitingPlan.expanded, waitingPlan.forcedCollapse,
                    waitingPlan.lanes, waitingCount, waitingPlan.hidden,
                    (double)waitingPlan.height,
                    flowPlan.parent.header, flowPlan.parent.expanded,
                    flowPlan.parent.forcedCollapse, (double)flowPlan.height,
                    flowPlan.delivery.header, flowPlan.delivery.expanded,
                    flowPlan.delivery.forcedCollapse, flowPlan.delivery.lanes,
                    deliveryCount, flowPlan.delivery.hidden,
                    flowPlan.service.header, flowPlan.service.expanded,
                    flowPlan.service.forcedCollapse, flowPlan.service.lanes,
                    serviceCount, flowPlan.service.hidden,
                    hiddenLanes, (double)layout.cursor, (double)layout.limit,
                    (double)sectionBottom);

    // Hover probe, then the hovered lane's tooltip LAST so it sits above every
    // lane, clamped to the panel rect (window x/y/width, grown bottom = our final
    // sectionBottom) and to the part of it that is on screen.
    TooltipProbe("station", window, TT_DOMAIN_STATION, building->logicalId,
                 g_statsRuntimeFeatures.stationTooltips != 0);
    TooltipEndFrame(window, dpi, font,
                    sectionBottom > bottom ? sectionBottom : bottom, scrollPixels);

    *newBottom = sectionBottom;
    bool valid = _finite(*newBottom) && *newBottom > bottom &&
                 *newBottom - bottom <= STATS_STATION_MAX_GROW;
    return valid ? true : RejectStationChart(0x100, "final_bottom");
}

// --- Panel-routing diagnostic -------------------------------------------------
// "The warehouse window will not open" is not observable from a hook that never
// fires: hook_calls=0 says only that the game did not call THAT builder, and is
// byte-for-byte identical whether no warehouse exists, the warehouse is routed to
// a builder we do not hook (subtype 0x1D vehicle storage -> 0x71C890, or one of the
// shared state "bypass" builders), or no panel opened at all.
//
// So this reports every subject a hook sees, one line per distinct
// (tag, type, subtype), INCLUDING type=-1 for a window with no building subject and
// including window kinds we do not recognise - a panel we cannot classify still
// leaves a line, which is the whole point. `hook=window` is the widest observer:
// the shared per-window base 0x72EDE0, which the open-window renderer calls for
// EVERY window it draws (69 call sites in FUN_1406EA0E3), so a panel that opens at
// all is seen even when no builder we hook ever runs.
//
// Cross-read with STORAGE_HEALTH live=N (type-5 warehouses the collector sees):
//   live=0                                 -> nothing to open
//   live>0, no `hook=window type=5` line   -> clicking it opens no panel at all
//   `hook=window type=5` but no `hook=storage` -> the game routed it to a builder
//                                              we do not hook (read the subtype)
// Read-only, guarded, one-shot per key: it never draws and never writes a window.
#define SUBJECT_TRACE_SLOTS 24
static volatile LONG g_subjectTraceCount;
static volatile LONG g_subjectTraceDone;      // fast path once every slot is used
static volatile LONG g_subjectTraceKey[SUBJECT_TRACE_SLOTS];

// The window one of our own builder hooks has just been given, until the call that ends its
// draw. Whoever else gets to that call leaves it alone.
static void* g_builderDrewWindow;

static __declspec(noinline) void ReadWindowSubject(unsigned char* window, int& type, int& subtype,
                                                    int& hidden, int& kind, int& mode)
{
    if (!StatsSampleRange(window, W_WINDOW_MODE + sizeof(int))) return;
    hidden = window[W_HIDDEN];
    kind = *(int*)(window + W_WINDOW_KIND);
    mode = *(int*)(window + W_WINDOW_MODE);
    // A window with no building subject is still worth a line (type stays -1).
    unsigned char* building = *(unsigned char**)(window + W_BUILDING);
    if (!StatsSampleRange(building, B_TYPEDESC + sizeof(void*))) return;
    unsigned char* typeDesc = *(unsigned char**)(building + B_TYPEDESC);
    if (!StatsSampleRange(typeDesc, T_BUILDING_SUBTYPE + sizeof(int))) return;
    type = *(int*)(typeDesc + T_BUILDING_TYPE);
    subtype = *(int*)(typeDesc + T_BUILDING_SUBTYPE);
}

__declspec(noinline) void StatsRenderNoteWindowSubject(const char* tag, void* windowPointer)
{
    if (tag && strcmp(tag, "window") != 0) g_builderDrewWindow = windowPointer;
    // Steady-state cost on the shared per-window path is ONE atomic load: once the
    // table is full nothing below runs, and no game memory is touched.
    if (!g_host || !windowPointer || !tag) return;
    if (InterlockedCompareExchange(&g_subjectTraceDone, 0, 0)) return;

    unsigned char* window = (unsigned char*)windowPointer;
    int type = -1, subtype = -1, hidden = -1, kind = -1, mode = -1;
    __try { ReadWindowSubject(window, type, subtype, hidden, kind, mode); }
    __except (g_host->faultFilter("stats panel subject trace", GetExceptionInformation()))
    {
        return;   // diagnostic only: never disable a render lane over it
    }
    // Distinct on (first byte of the tag, type, subtype) - enough to separate the
    // hooks without holding a string table on the render thread.
    LONG key = ((LONG)(unsigned char)tag[0] << 24) ^ ((type & 0xFFF) << 12) ^ (subtype & 0xFFF);
    LONG count = InterlockedCompareExchange(&g_subjectTraceCount, 0, 0);
    for (LONG i = 0; i < count && i < SUBJECT_TRACE_SLOTS; ++i)
        if (InterlockedCompareExchange(&g_subjectTraceKey[i], 0, 0) == key) return;
    if (count >= SUBJECT_TRACE_SLOTS)
    {
        if (InterlockedExchange(&g_subjectTraceDone, 1) == 0)
            g_host->log("stats PANEL_SUBJECT trace full (%d distinct subjects) - "
                        "no further lines", SUBJECT_TRACE_SLOTS);
        return;
    }
    InterlockedExchange(&g_subjectTraceKey[count], key);
    InterlockedExchange(&g_subjectTraceCount, count + 1);
    g_host->log("stats PANEL_SUBJECT hook=%s type=%d subtype=0x%X kind=%d mode=%d hidden=%d",
                tag, type, subtype, kind, mode, hidden);
}

int StatsRenderGraphState(void)
{
    return (int)InterlockedCompareExchange(&g_graphEnabled, 0, 0);
}

int StatsRenderInteractionState(void)
{
    return (int)InterlockedCompareExchange(&g_interactionEnabled, 0, 0);
}

bool StatsRenderClaimRenderThread(void)
{
    LONG threadId = (LONG)GetCurrentThreadId();
    LONG owner = InterlockedCompareExchange(&g_renderThreadId, threadId, 0);
    if (owner != 0 && owner != threadId && g_host && g_host->log &&
        InterlockedCompareExchange(&g_renderThreadRejectLogged, 1, 0) == 0)
        g_host->log("stats RENDER_THREAD reject current=%ld owner=%ld", threadId, owner);
    return owner == 0 || owner == threadId;
}

static bool RenderThreadClaimSelfTest(void)
{
    volatile LONG owner = 0;
    if (InterlockedCompareExchange(&owner, 101, 0) != 0) return false;
    if (InterlockedCompareExchange(&owner, 202, 0) != 101) return false;
    InterlockedExchange(&owner, 0); // mirrors the load-state seam reset above
    return InterlockedCompareExchange(&owner, 202, 0) == 0;
}

unsigned long StatsRenderThreadId(void)
{
    return (unsigned long)InterlockedCompareExchange(&g_renderThreadId, 0, 0);
}

static bool PublishHistoryRequest(ChartInteractionState* state,
                                  const StatsRenderFactoryRef* factory,
                                  long long startOrdinal, long long endOrdinal)
{
    LONG liveRevision = InterlockedCompareExchange(&g_liveHistoryRevision, 0, 0);
    if (state->requestId && state->requestedStartOrdinal == startOrdinal &&
        state->requestedEndOrdinal == endOrdinal && state->liveRevision == liveRevision)
        return true;
    if (InterlockedCompareExchange(&g_historyRequestGate, 1, 0) != 0)
        return false;
    LONG64 head = InterlockedCompareExchange64(&g_historyRequestHead, 0, 0);
    LONG64 tail = InterlockedCompareExchange64(&g_historyRequestTail, 0, 0);
    ExpectedHistoryResponse* expected = NULL;
    ExpectedHistoryResponse* freeExpected = NULL;
    for (int i = 0; i < RENDER_FACTORY_CAPACITY; ++i)
    {
        ExpectedHistoryResponse* candidate = &g_expectedHistoryResponses[i];
        if (!candidate->used)
        {
            if (!freeExpected) freeExpected = candidate;
            continue;
        }
        if (candidate->loadState == factory->loadState &&
            candidate->logicalId == factory->logicalId &&
            candidate->generation == factory->generation)
        {
            expected = candidate;
            break;
        }
    }
    if (!expected) expected = freeExpected;
    if (head - tail >= RENDER_HISTORY_REQUEST_CAPACITY || !expected)
    {
        InterlockedExchange(&g_historyRequestGate, 0);
        return false;
    }
    StatsRenderHistoryRequest* request =
        &g_historyRequests[head % RENDER_HISTORY_REQUEST_CAPACITY];
    request->requestId = InterlockedIncrement(&g_historyRequestId);
    request->loadState = factory->loadState;
    request->startOrdinal = startOrdinal;
    request->endOrdinal = endOrdinal;
    request->factory = *factory;
    expected->used = 1;
    expected->loadState = factory->loadState;
    expected->logicalId = factory->logicalId;
    expected->generation = factory->generation;
    expected->requestId = request->requestId;
    MemoryBarrier();
    InterlockedExchange64(&g_historyRequestHead, head + 1);
    state->requestId = request->requestId;
    state->requestedStartOrdinal = startOrdinal;
    state->requestedEndOrdinal = endOrdinal;
    state->liveRevision = liveRevision;
    InterlockedExchange(&g_historyRequestGate, 0);
    return true;
}

// Water is sampled on site, independently of connected inputs and map-wide
// treatment. Keep each trace in its own hit rectangle, even at equal values.
static float DrawFactoryWaterHistory(const StatsRenderDailyFrame* frames, int count,
                                     void* font, float x, float y, float dpi)
{
    if (count <= 0 || count > STATS_RENDER_FULL_DAYS) return 0.0f;
    bool measured = false;
    for (int i = 0; i < count; ++i) measured |= frames[i].waterDays > 0;
    if (!measured) return 0.0f;

    const float width = dpi * 252.0f;
    const float plotY = y + dpi * 30.0f, height = dpi * 32.0f;
    for (int lane = 0; lane < 2; ++lane)
    {
        RenderDay points[STATS_RENDER_FULL_DAYS] = {};
        for (int i = 0; i < count; ++i)
        {
            const StatsRenderDailyFrame& day = frames[i];
            RenderDay& p = points[i];
            p.year = day.year;
            p.day = day.day;
            p.epochHash = day.epochHash;
            p.observedDays = lane ? day.qualityDays : day.waterDays;
            p.present = p.observedDays > 0;
            if (p.present)
                p.quantity = lane ? day.waterQualityPercent : 100.0 - day.waterLowFlowPercent;
        }
        const float left = x + lane * dpi * 270.0f;
        const wchar_t* title = StatsText(lane ? STATS_TEXT_FACTORY_WATER_QUALITY
                                              : STATS_TEXT_FACTORY_WATER_SUPPLY);
        wchar_t label[256];
        const RenderDay& last = points[count - 1];
        if (last.present)
            _snwprintf_s(label, _countof(label), _TRUNCATE, L"%ls  %.1f%%", title, last.quantity);
        else
            _snwprintf_s(label, _countof(label), _TRUNCATE, L"%ls  --", title);
        PanelHeading(font, left, y, width, dpi * 24.0f, dpi, label);
        DrawGraphRule(left, left + width, plotY + height, dpi);
        const C3DColor colour = lane ? kSeriesColors[3] : kSeriesColors[1];
        DrawGraphSegments(points, count, left, plotY, width, height, dpi,
                          0.0, 100.0, &colour, 2.0f, false, 0.0f);
        // A wet day surrounded by gaps has no segments but is still a point.
        const long long first = (long long)points[0].year * 365 + points[0].day;
        const long long span = (long long)last.year * 365 + last.day - first;
        for (int i = 0; i < count; ++i)
        {
            if (!points[i].present || (i && points[i-1].present) ||
                (i + 1 < count && points[i+1].present)) continue;
            const long long date = (long long)points[i].year * 365 + points[i].day;
            const float at = left + width * (span > 0 ? (float)(date - first) / span : 0.5f);
            const float top = plotY + height * (1.0f - (float)points[i].quantity / 100.0f);
            PanelStrip(at - dpi * 2, top - dpi * 2, dpi * 4, dpi * 4, colour);
        }
        TooltipHitTest(TT_DOMAIN_FACTORY, lane ? "factory.water_quality" : "factory.water_supply",
                       NULL, left, y, left + width, plotY + height);
        TooltipHitPoint(points, count, left, plotY, width, height, dpi, L"%", SPARK_PRECISION);
    }
    return dpi * 72.0f;
}

static void DrawFullChartInteractionProbe(void* game, unsigned char* window,
                                          const StatsRenderFactoryRef* factory,
                                          const RenderDay* days, int count, double maximum,
                                           const StatsRenderDailyFrame* fullFrames,
                                            int fullCount, long long durableStart,
                                            long long durableEnd,
                                          void* font, float baseX, float dpi)
{
    if (!StatsSampleRange(window + W_BOTTOM, sizeof(float))) return;
    ChartInteractionState* state = FindChartInteraction(factory->loadState,
        factory->logicalId, factory->generation, 1);
    if (!state) return;
    if (durableStart < 0 || durableEnd < durableStart)
        PublishHistoryRequest(state, factory, -1, -1);

    float bottom = *(float*)(window + W_BOTTOM);
    if (!_finite(bottom)) return;
    float rowHeight = dpi * 25.0f;
    float triggerX = baseX + dpi * 30.0f;
    float triggerY = bottom + dpi * 20.0f;
    bool collapsed = !state->expanded;
    bool newCollapsed = SafeDrawExpandControl(game, window,
                                              PanelExpanderX(triggerX, dpi),
                                              triggerY + dpi * 10.0f, collapsed);
    state->expanded = !newCollapsed;
    if (collapsed != newCollapsed)
        g_host->log("stats M3 full-chart native control factory=%d expanded=%d",
                    factory->logicalId, state->expanded);
    PanelHeading(font, triggerX, triggerY - dpi, dpi * 522, rowHeight, dpi, L"Detailed chart");
    // Hover: the expander row itself, so the collapsed panel still explains what
    // opening it gets you.
    TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_DETAILED, NULL,
                   triggerX - dpi * 24.0f, triggerY - dpi * 6.0f,
                   triggerX + dpi * 522.0f, triggerY + rowHeight - dpi);
    float newBottom = triggerY + rowHeight;
    if (state->expanded)
    {
        if (durableStart >= 0 && durableEnd >= durableStart)
        {
            float controlsHeight = g_statsRuntimeFeatures.dateControls
                ? DrawDateRangeControls(game, window, state, fullFrames, fullCount,
                                        durableStart, durableEnd,
                                        font, triggerX, newBottom, dpi)
                : 0.0f;
            long long requestedStart = durableStart;
            long long requestedEnd = durableEnd;
            if (state->datePreset == 5)
                requestedStart = requestedEnd = -1;
            else
                ComputeDateBounds(state, durableStart, durableEnd,
                                  &requestedStart, &requestedEnd);
            PublishHistoryRequest(state, factory, requestedStart, requestedEnd);
            const StatsRenderDailyFrame* filteredFrames = fullFrames;
            int filteredCount = g_statsRuntimeFeatures.dateControls
                ? FilterDateRange(state, fullFrames, fullCount, durableStart, durableEnd,
                                  &filteredFrames)
                : fullCount;
            controlsHeight += DrawFactoryLimitLine(factory, filteredFrames, filteredCount, font,
                                                   triggerX, newBottom + controlsHeight, dpi);
            controlsHeight += DrawFactoryWaterHistory(filteredFrames, filteredCount, font,
                                                      triggerX, newBottom + controlsHeight, dpi);
            float chartHeight = DrawActualFactoryHistory(factory, filteredFrames,
                                                         filteredCount, font, triggerX,
                                                         newBottom + controlsHeight,
                                                         dpi,
                                                         1200.0f - (newBottom - bottom) -
                                                         controlsHeight);
            newBottom += controlsHeight + chartHeight;
        }
        else
        {
            DrawExpandedPrimaryChart(days, count, maximum, factory->primaryOutputUnit,
                                     font, triggerX, newBottom, dpi);
            newBottom += dpi * 165.0f;
            newBottom += DrawFactoryWaterHistory(fullFrames, fullCount, font, triggerX, newBottom, dpi);
        }
    }
    *(float*)(window + W_BOTTOM) = newBottom;

    if (InterlockedCompareExchange(&g_interactionLogged, 1, 0) == 0)
        g_host->log("stats M3 full-chart interaction probe active bottom=%.1f dpi=%.3f",
                    bottom, dpi);
}

// --- Heating, treatment and power plants, and what panel_families.h lists ----------
// All are drawn below the game's own content, and all have a 64-day daily tail and a binned
// ring of everything. One body draws any: a title that folds, one summary line, the shared
// date controls and a column of lanes.
#define UTILITY_LANES 14
#define UTILITY_FRAMES 96
#define UTILITY_H_LANE 92.0f
#define UTILITY_H_HEADING 24.0f
static RenderDay g_utilitySeriesScratch[UTILITY_LANES][UTILITY_FRAMES];
// Beside a point: the most there could have been, and for a good the share of the time it was
// gone. Zero in panels that do not have them.
static double g_utilityCapacityScratch[UTILITY_LANES][UTILITY_FRAMES];
static RenderDay g_utilityShareScratch[UTILITY_LANES][UTILITY_FRAMES];
// How the loads of the vehicles out were on a frame, for the lanes with `split`. What is neither
// full nor part loaded is empty.
struct LoadSplit { bool known; double full; double part; };
static LoadSplit g_utilitySplitScratch[UTILITY_FRAMES];
static StatsRenderDailyFrame g_utilityDateScratch[UTILITY_FRAMES];
static_assert(HEAT_HISTORY_RENDER_DAYS <= UTILITY_FRAMES && HEAT_HISTORY_SPAN_FRAMES <= UTILITY_FRAMES &&
              HEAT_SPAN_METRICS <= UTILITY_LANES, "heat outgrew the utility scratch");

struct UtilityLane
{
    const wchar_t* label;
    const wchar_t* unit;
    const char* tooltipKey;
    const wchar_t* heading; // a section title above this lane, or NULL
    C3DColor color;
    // For the panels of panel_families.h; zero elsewhere.
    int metric;
    int shareMetric; // of a good: the share of the time it was gone
    bool percent;    // kept from 0 to 1
    bool ofCapacity; // shown as "12.0 / 15"
    bool ratio;      // shown and drawn as a share of its capacity; needs `percent` too
    bool fine;       // may be far below 1, and gets the decimals for it
    bool ofSome;     // there may be none it is of, and then it has no value
    bool split;      // a load: its tooltip says how many were full, part loaded and empty
    bool splitCaption; // and so does its caption, in place of its own figure
};

// How far the ring reaches. Whose ring it is only `fill` knows.
struct UtilitySpan { int count; long long first; long long last; long long width; };

struct UtilityPanel
{
    int tooltipDomain;
    int interactionDomain;
    long long loadState;
    int logicalId;
    int generation;
    const wchar_t* title;
    const wchar_t* summary; // may be empty
    unsigned long summaryColour;
    const char* summaryKey;
    const wchar_t* more; // a second line under the summary, or NULL
    const char* moreKey;
    const wchar_t* jobs; // a third, or NULL, with a list for its tooltip
    const wchar_t* jobsList;
    float jobsButton; // how wide the button beside it is, which opens the dashboard on `building`; 0: none
    void* building;
    const UtilityLane* lanes;
    int laneCount;
    // Fills one frame of every lane from the daily tail or from the ring. Returns the last day
    // of a frame of the ring.
    int (*fill)(const void* history, bool span, int frame, RenderDay* const* points);
    const void* history;
    int dayCount;
    UtilitySpan ring;
    float maximumGrowth; // pixels; 0 is 1200
};

#define JOB_BUTTON_GAP 8.0f

// A word to click on, as the tabs of the dates are made: the game's own control takes the click, so it
// knows what window lies on top, and the button covers it.
static bool DrawTextButton(void* game, void* window, void* font, float x, float y, float width, float dpi, const wchar_t* text)
{
    bool pressed = false;
    // One control answers 13 to either side of its middle: close enough to leave no gap between two.
    const int hits = 1 + (int)ceilf((width - dpi * 30.0f) / (dpi * 26.0f));
    for (int i = 0; i < hits; ++i)
        pressed |= DrawMomentaryControl(game, window, hits < 2 ? x + width * 0.5f
            : x + dpi * 15.0f + (width - dpi * 30.0f) * (float)i / (float)(hits - 1), y + dpi * 13.0f, true);
    DrawControlFill(x, y, width, dpi * 27.0f, dpi, false);
    DrawControlOutline(x, y, width, dpi * 27.0f, dpi, false);
    PanelLabel(font, x, y, width, dpi * 27.0f, dpi, kChartControlTheme.text, text);
    return pressed;
}

static UtilitySpan RingOf(const HeatSpanRing* ring)
{
    UtilitySpan span = { ring->count, ring->durableStartOrdinal, ring->durableEndOrdinal,
                         ring->bucketWidth };
    return span;
}

static int FillUtilityFrames(const UtilityPanel* panel, bool span)
{
    int count = span ? panel->ring.count : panel->dayCount;
    memset(g_utilitySeriesScratch, 0, sizeof(g_utilitySeriesScratch));
    memset(g_utilityCapacityScratch, 0, sizeof(g_utilityCapacityScratch));
    memset(g_utilityShareScratch, 0, sizeof(g_utilityShareScratch));
    memset(g_utilityDateScratch, 0, sizeof(g_utilityDateScratch));
    memset(g_utilitySplitScratch, 0, sizeof(g_utilitySplitScratch));
    for (int frame = 0; frame < count; ++frame)
    {
        RenderDay* points[UTILITY_LANES];
        for (int lane = 0; lane < UTILITY_LANES; ++lane)
            points[lane] = &g_utilitySeriesScratch[lane][frame];
        const int lastOrdinal = panel->fill(panel->history, span, frame, points);
        g_utilityDateScratch[frame].year = points[0]->year;
        g_utilityDateScratch[frame].day = points[0]->day;
        if (span) g_utilityDateScratch[frame].lastOrdinal = lastOrdinal;
    }
    return count;
}

static void SetPoint(RenderDay* point, int year, int day, int observedDays, double quantity)
{
    point->year = year;
    point->day = day;
    point->present = observedDays > 0 ? 1 : 0;
    point->observedDays = observedDays;
    point->quantity = observedDays > 0 ? quantity : 0.0;
}

// How much of the days shown a good was gone, 0 to 1. -1 when no day says.
static double MeanShare(const RenderDay* shares, int count)
{
    double total = 0.0;
    int days = 0;
    for (int i = 0; i < count; ++i)
        if (shares[i].present)
        {
            total += shares[i].quantity * shares[i].observedDays;
            days += shares[i].observedDays;
        }
    return days ? total / days : -1.0;
}

// A share as a percentage that never reads as none when there was some. `approximate` marks it
// with ~, unless it is all or nothing, which holds for any part of the days it is of.
static const wchar_t* ShareText(double share, bool approximate, wchar_t (&text)[16])
{
    const double percent = share * 100.0;
    if (percent > 0.0 && percent < 0.1) return L"<0.1";
    swprintf_s(text, 16, L"%ls%.*f", approximate && share > 0.0 && share < 1.0 ? L"~" : L"",
               percent > 0.0 && percent < 9.95 ? 1 : 0, percent);
    return text;
}

// The three shares in whole percent, or in tenths when one of them needs that, rounded together so
// that what is printed adds up to 100: what rounding down leaves over goes to the largest remainders,
// and of equal ones to the last. A share too small for a tenth still does not read as none.
static const wchar_t* SplitText(const LoadSplit* split, StatsTextId format, wchar_t (&text)[160])
{
    double shares[3] = { split->full, split->part, 1.0 - split->full - split->part };
    double total = 0.0;
    // They come from floats, so nothing at all can come out as a little more or less than 0.
    for (double& share : shares) { if (!(share > 1e-5)) share = 0.0; total += share; }
    int whole = 100, units[3] = {}, left;
    for (double& share : shares)
    {
        if (total > 0.0) share /= total;
        if (share > 0.0 && share < 0.0995) whole = 1000;
    }
    left = whole;
    for (int i = 0; i < 3; ++i) left -= units[i] = (int)(shares[i] * whole + 1e-4);
    for (; left > 0 && total > 0.0; --left)
    {
        int next = -1;
        for (int i = 0; i < 3; ++i)
            if (shares[i] > 0.0 && (next < 0 || shares[i] * whole - units[i] > shares[next] * whole - units[next] - 1e-3))
                next = i;
        if (next < 0) break;
        ++units[next];
    }
    wchar_t percent[3][16];
    for (int i = 0; i < 3; ++i)
    {
        const bool tenths = whole == 1000 && units[i] && (units[i] < 100 || units[i] % 10);
        if (shares[i] > 0.0 && !units[i]) wcscpy_s(percent[i], 16, L"<0.1");
        else swprintf_s(percent[i], 16, L"%.*f", tenths ? 1 : 0, units[i] * 100.0 / whole);
    }
    StatsFormat(text, sizeof(text) / sizeof(text[0]), format, percent[0], percent[1], percent[2]);
    return text;
}

// The panel font if `text` fits into `room` in it, and else the smaller one of the axes. The
// words are chosen to fit, but a figure can be long and the table can be edited by anybody.
static void* CaptionFont(void* font, void* axisFont, const wchar_t* text, float room, float dpi)
{
    const float width = PanelWidth(font, text, dpi);
    return width <= room ? font : axisFont;
}

// Prints `text` in the axis font on as many rows as it needs, and returns the height they take.
static float PrintRows(void* axisFont, float x, float y, unsigned long colour, const wchar_t* text,
                       float room, float dpi)
{
    static wchar_t rows[4][TT_LINE_CAP];
    int count = 1;
    if (PanelWidth(axisFont, text, dpi) > room)
        count = WrapTooltipMeasured(text, TooltipMeasureArmed(axisFont) ? axisFont : NULL,
                                    room, rows, 4, NULL, floorf(17.0f * dpi + 0.5f));
    if (count <= 1) PrintText(axisFont, x, y, colour, text);
    for (int row = 0; count > 1 && row < count; ++row)
        PrintText(axisFont, x, y + dpi * 19.0f * (float)row, colour, rows[row]);
    return dpi * (24.0f + 19.0f * (float)(count > 1 ? count - 1 : 0));
}

// `wider`: the frames reach past the selected period, so a share of it is not exact.
static void DrawUtilityLane(const UtilityPanel* panel, int laneIndex, int offset, int count,
                            long long bucketWidth, bool wider, void* font, void* axisFont,
                            float x, float y, float room, float dpi)
{
    static const C3DColor goneColor = { 0.62f, 0.02f, 0.02f, 1.0f };
    const UtilityLane* lane = &panel->lanes[laneIndex];
    const RenderDay* points = g_utilitySeriesScratch[laneIndex] + offset;
    const RenderDay* shares = g_utilityShareScratch[laneIndex] + offset;
    double maximum = 0.0, latest = 0.0, most = 0.0;
    int present = 0, newest = -1;
    for (int i = 0; i < count; ++i)
        if (points[i].present)
        {
            latest = points[i].quantity;
            newest = i;
            most = g_utilityCapacityScratch[laneIndex][offset + i];
            if (latest > maximum) maximum = latest;
            ++present;
        }
    float graphX = x + dpi * 58.0f, graphY = y + dpi * 25.0f;
    float graphWidth = dpi * 464.0f, graphHeight = dpi * 54.0f;
    TooltipHitTest(panel->tooltipDomain, lane->tooltipKey, NULL,
                   x, y - dpi * 4.0f, graphX + graphWidth, graphY + graphHeight);
    const int hovered = TooltipHitPoint(points, count, graphX, graphY, graphWidth, graphHeight, dpi,
                                        lane->unit, lane->fine ? FINE_DECIMALS : 1);
    if (present && lane->ofCapacity && most > 0.0)
        FillIndicator(x, graphY, graphHeight, dpi, latest / most);
    else if (present && lane->percent)
        FillIndicator(x, graphY, graphHeight, dpi, latest / 100.0);
    const LoadSplit* splits = g_utilitySplitScratch + offset;
    wchar_t split[160] = {};
    if (lane->split)
    {
        const int frame = hovered >= 0 ? hovered : newest;
        if (frame >= 0 && splits[frame].known)
            TooltipNote(lane->tooltipKey, SplitText(&splits[frame], STATS_TEXT_LOAD_SPLIT, split));
        split[0] = 0;
        if (lane->splitCaption && newest >= 0 && splits[newest].known)
            SplitText(&splits[newest], STATS_TEXT_LOAD_SPLIT, split);
    }
    const TextNumber amount = lane->fine ? FineNumber(latest) : TextNumber(latest, 1);
    const double gone = lane->shareMetric ? MeanShare(shares, count) : -1.0;
    if (hovered >= 0 && gone > 0.0 && shares[hovered].present)
    {
        wchar_t percent[32], note[96];
        swprintf_s(percent, _countof(percent), L"%.7g", shares[hovered].quantity * 100.0);
        StatsFormat(note, _countof(note), STATS_TEXT_GOODS_EMPTY, percent);
        TooltipNote(lane->tooltipKey, note);
    }
    // The caption carries the resolution, like the other panels' headings: a binned frame
    // labelled "latest complete day" would state a number no single day had.
    wchar_t caption[320];
    const size_t capacity = sizeof(caption) / sizeof(caption[0]);
    unsigned long colour = PANEL_DATA_COLOUR;
    if (present && gone >= 0.0)
    {
        wchar_t percent[16];
        StatsFormat(caption, capacity, STATS_TEXT_GOODS_LANE, lane->label, amount,
                    ShareText(gone, wider, percent));
        if (gone > 0.0) colour = PANEL_LABEL_COLOUR;
    }
    else if (present)
    {
        wchar_t basis[64], value[64];
        if (lane->ofCapacity && most > 0.0)
            swprintf_s(value, sizeof(value) / sizeof(value[0]), L"%ls / %ls", amount.text,
                       (lane->fine && most != floor(most) ? FineNumber(most) : TextNumber(most, 0)).text);
        else wcscpy_s(value, sizeof(value) / sizeof(value[0]), amount);
        if (bucketWidth > 1)
            StatsFormat(basis, sizeof(basis) / sizeof(basis[0]), STATS_TEXT_LATEST_AVERAGE,
                        TextNumber((double)bucketWidth));
        else wcsncpy_s(basis, sizeof(basis) / sizeof(basis[0]),
                       StatsText(STATS_TEXT_LATEST_COMPLETE_DAY), _TRUNCATE);
        if (split[0]) _snwprintf_s(caption, capacity, _TRUNCATE, L"%ls  %ls", split, basis);
        else _snwprintf_s(caption, capacity, _TRUNCATE, L"%ls  %ls %ls  %ls", lane->label, value,
                          lane->unit, basis);
    }
    else
    {
        _snwprintf_s(caption, capacity, _TRUNCATE, L"%ls - %ls", lane->label,
                     StatsText(STATS_TEXT_NO_COMPLETE_DAY));
        colour = PANEL_AXIS_COLOUR;
    }
    PrintText(CaptionFont(font, axisFont, caption, room, dpi), x, y, colour, caption);
    PrintText(axisFont, x, graphY, PANEL_AXIS_COLOUR,
              lane->fine && maximum > 0.0 && maximum < 10.0 ? FineNumber(maximum) : TextNumber(maximum));
    PrintText(axisFont, x, graphY + graphHeight - dpi * 16.0f, PANEL_AXIS_COLOUR, L"0");
    DrawGraphRule(graphX, graphX + graphWidth, graphY, dpi);
    DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight * 0.5f, dpi);
    DrawGraphRule(graphX, graphX + graphWidth, graphY + graphHeight, dpi);
    if (present >= 2 && gone > 0.0) // under the stock, and to its own scale: up is all day
        DrawGraphSegments(shares, count, graphX, graphY, graphWidth, graphHeight,
                          dpi, 0.0, 1.0, &goneColor, 1.5f, false, 0.0f);
    if (present >= 2)
        DrawGraphSegments(points, count, graphX, graphY, graphWidth, graphHeight,
                          dpi, 0.0, maximum, &lane->color, 2.75f, false, 0.0f);
}

// How many lanes fit in `room` DPI units, the time axis under them included. All of them, or
// as many as leave a row to say that some are missing.
static int UtilityLanesThatFit(const UtilityPanel* panel, float room)
{
    float used = 16.0f;
    int fit = 0;
    for (int lane = 0; lane < panel->laneCount; ++lane)
    {
        used += UTILITY_H_LANE + (panel->lanes[lane].heading ? UTILITY_H_HEADING : 0.0f);
        if (used + (lane + 1 < panel->laneCount ? 22.0f : 0.0f) <= room) fit = lane + 1;
    }
    return fit;
}

// Draws below `bottom` and returns the new bottom.
static float DrawUtilityPanel(void* game, void* window, const UtilityPanel* panel, void* font,
                              float baseX, float bottom, float dpi)
{
    ChartInteractionState* state = FindChartInteraction(panel->loadState, panel->logicalId,
        panel->generation, panel->interactionDomain);
    if (!state) return bottom;
    void* axisFont = AxisFontOr(font);
    const float x = baseX + dpi * 30.0f;
    const float room = WindowTextRoom((unsigned char*)window, x, dpi);
    float y = bottom + dpi * 20.0f;

    // The daily tail when it holds every day of the selection the archive has, the ring
    // otherwise: the rule of the warehouse, station and mine panels.
    const UtilitySpan* ring = &panel->ring;
    const bool controls = g_statsRuntimeFeatures.dateControls && ring->count > 0 &&
                          InterlockedCompareExchange(&g_interactionEnabled, 0, 0) > 0;
    const long long first = ring->count > 0 ? ring->first : -1;
    const long long last = ring->count > 0 ? ring->last : -1;
    int count = FillUtilityFrames(panel, false);
    bool span = RingGoesBackFurther(ring->count, first, count, g_utilityDateScratch[0].year,
                                    g_utilityDateScratch[0].day);
    if (controls)
    {
        long long start = first, end = last;
        ComputeDateBounds(state, first, last, &start, &end);
        if (start < first) start = first;
        if (end > last) end = last;
        span = !(count > 0 && end >= start &&
                 start >= (long long)g_utilityDateScratch[0].year * 365 + g_utilityDateScratch[0].day &&
                 end <= (long long)g_utilityDateScratch[count - 1].year * 365 +
                        g_utilityDateScratch[count - 1].day);
    }
    if (span) count = FillUtilityFrames(panel, true);
    const long long bucketWidth = span && ring->width > 1 ? ring->width : 1;
    TooltipSetRange(bucketWidth, first, last);

    wchar_t title[128];
    if (bucketWidth > 1)
        StatsFormat(title, sizeof(title) / sizeof(title[0]), STATS_TEXT_DAY_AVERAGES, panel->title,
                    TextNumber((double)bucketWidth));
    else wcsncpy_s(title, sizeof(title) / sizeof(title[0]), panel->title, _TRUNCATE);
    PanelHeading(font, x, y - dpi, room, dpi * 24, dpi, title);
    state->expanded = !SafeDrawExpandControl(game, window, PanelExpanderX(x, dpi),
                                             y + dpi * 11.0f, !state->expanded);
    y += dpi * 25.0f;
    if (panel->summary[0])
    {
        const float height = PrintRows(axisFont, x, y, panel->summaryColour, panel->summary, room, dpi);
        TooltipHitTest(panel->tooltipDomain, panel->summaryKey, NULL,
                       x, y - dpi * 3.0f, x + dpi * 522.0f, y + height - dpi * 5.0f);
        y += height;
    }
    if (panel->more && panel->more[0])
    {
        const float height = PrintRows(axisFont, x, y, PANEL_DATA_COLOUR, panel->more, room, dpi);
        TooltipHitTest(panel->tooltipDomain, panel->moreKey, NULL,
                       x, y - dpi * 3.0f, x + dpi * 522.0f, y + height - dpi * 5.0f);
        y += height;
    }
    if (panel->jobs && panel->jobs[0])
    {
        const float button = panel->jobsButton, words = button > 0.0f ? room - button - dpi * JOB_BUTTON_GAP : room;
        const float height = dpi * (button > 0.0f ? 27.0f : 24.0f);
        PanelLabel(axisFont, x, y, words, height, dpi, PANEL_DATA_COLOUR, panel->jobs, false);
        TooltipHitTest(panel->tooltipDomain, TT_JOBS, NULL, x, y - dpi * 3.0f,
                       x + (words < dpi * 522.0f ? words : dpi * 522.0f), y + height - dpi * 5.0f);
        TooltipList(TT_JOBS, panel->jobsList);
        if (button > 0.0f && DrawTextButton(game, window, axisFont, x + room - button, y, button, dpi, StatsText(STATS_TEXT_JOB_BUTTON)))
            DashboardOpenForBuilding(panel->building, DASHBOARD_TAB_LOGISTICS);
        y += button > 0.0f ? dpi * 32.0f : height;
    }
    if (!state->expanded) return y;

    // Charts before controls: a panel with room for one of them shows the chart.
    const float limit = bottom + (panel->maximumGrowth > 0.0f ? panel->maximumGrowth : 1200.0f);
    const bool drawControls = controls &&
        UtilityLanesThatFit(panel, (limit - y) / dpi - 156.0f) > 0;
    if (drawControls)
        y += DrawDateRangeControls(game, window, state, g_utilityDateScratch, count, first, last,
                                   axisFont, x, y, dpi) + dpi * 8.0f;
    const StatsRenderDailyFrame* dates = g_utilityDateScratch;
    if (controls) count = FilterDateRange(state, g_utilityDateScratch, count, first, last, &dates);
    const int offset = count > 0 ? (int)(dates - g_utilityDateScratch) : 0;
    wchar_t shown[160];
    const bool wider = controls && PeriodShownIsWider(state, dates, count, bucketWidth, first, last,
                                                      shown, sizeof(shown) / sizeof(shown[0]));
    if (wider && UtilityLanesThatFit(panel, (limit - y) / dpi - 22.0f) > 0)
        y += PrintRows(axisFont, x, y, PANEL_LABEL_COLOUR, shown, room, dpi) - dpi * 2.0f;
    const int lanes = UtilityLanesThatFit(panel, (limit - y) / dpi);
    for (int lane = 0; lane < lanes; ++lane)
    {
        if (panel->lanes[lane].heading)
        {
            PanelHeading(font, x, y, room, dpi * UTILITY_H_HEADING, dpi, panel->lanes[lane].heading);
            y += dpi * UTILITY_H_HEADING;
        }
        DrawUtilityLane(panel, lane, offset, count, bucketWidth, wider, font, axisFont, x, y, room, dpi);
        y += dpi * UTILITY_H_LANE;
    }
    if (lanes > 0 && count > 0)
    {
        DrawTimeAxis(dates, count, axisFont, x + dpi * 58.0f, y - dpi * 13.0f,
                     dpi * 464.0f, dpi, true);
        y += dpi * 16.0f;
    }
    if (lanes < panel->laneCount)
    {
        wchar_t hidden[96];
        StatsFormat(hidden, sizeof(hidden) / sizeof(hidden[0]), STATS_TEXT_LANES_HIDDEN,
                    TextNumber(panel->laneCount - lanes));
        PrintText(axisFont, x, y, PANEL_AXIS_COLOUR, hidden);
        y += dpi * 22.0f;
    }
    return y;
}

// What both draws need from the window. False leaves the panel as the game drew it.
struct UtilityWindow { void* font; float dpi, baseX, baseY, bottom; };
static bool ReadUtilityWindow(unsigned char* window, UtilityWindow* out)
{
    if (!StatsSampleRange(window, W_BOTTOM + sizeof(float)) || !StatsSampleRange(g_exeBase + P_DPI, sizeof(float)) ||
        !StatsSampleRange(g_exeBase + P_PANEL_FONT, sizeof(void*))) return false;
    out->font = *(void**)(g_exeBase + P_PANEL_FONT);
    out->dpi = LayoutFloat(P_DPI);
    out->baseX = *(float*)(window + W_X) + *(float*)(window + W_OFFX);
    out->baseY = *(float*)(window + W_Y) + *(float*)(window + W_OFFY);
    out->bottom = *(float*)(window + W_BOTTOM);
    return out->font && _finite(out->dpi) && out->dpi >= 0.25f && out->dpi <= 8.0f &&
           _finite(out->baseX) && _finite(out->baseY) && _finite(out->bottom);
}

// The building a visible window shows if its primary type is between `low` and `high`.
static __declspec(noinline) unsigned char* ProbeWindowBuilding(unsigned char* window, int low, int high, int* type)
{
    if (!StatsSampleRange(window, W_BUILDING + sizeof(void*)) || window[W_HIDDEN]) return NULL;
    unsigned char* building = *(unsigned char**)(window + W_BUILDING);
    if (!StatsSampleRange(building, B_TYPEDESC + sizeof(void*))) return NULL;
    unsigned char* typeDesc = *(unsigned char**)(building + B_TYPEDESC);
    if (!StatsSampleRange(typeDesc, T_BUILDING_TYPE + sizeof(int))) return NULL;
    *type = *(int*)(typeDesc + T_BUILDING_TYPE);
    return *type >= low && *type <= high ? building : NULL;
}

// A stale subject skips this window, not every panel using the factory builder.
// Keep the loads in a separate frame so none can move ahead of __try.
static __declspec(noinline) unsigned char* WindowBuilding(unsigned char* window, int low, int high, int* type)
{
    __try { return ProbeWindowBuilding(window, low, high, type); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}

static void GrowWindow(unsigned char* window, float bottom, float newBottom, float maximum = 1200.0f)
{
    if (_finite(newBottom) && newBottom > bottom && newBottom - bottom <= maximum)
        *(float*)(window + W_BOTTOM) = newBottom;
}

#if STATS_FEAT_HEAT_HISTORY
static int FillHeatFrame(const void* source, bool span, int frame, RenderDay* const* points)
{
    const HeatRenderBuilding* history = (const HeatRenderBuilding*)source;
    if (span)
    {
        const HeatSpanBucket* bucket = &history->span.buckets[frame];
        for (int lane = 0; lane < HEAT_SPAN_METRICS; ++lane)
        {
            double value = 0.0;
            bool present = HeatSpanRingValue(bucket, lane, &value, NULL);
            SetPoint(points[lane], bucket->year, bucket->day,
                     present ? bucket->values[lane].observations : 0,
                     lane == HEAT_SPAN_FACTOR ? value * 100.0 : value);
        }
        return bucket->lastOrdinal;
    }
    const HeatRenderDay* day = &history->days[frame];
    SetPoint(points[HEAT_SPAN_GENERATED], day->year, day->day, day->generatedValid, day->generatedGJ);
    SetPoint(points[HEAT_SPAN_FUEL_CONSUMED], day->year, day->day, day->fuelConsumedValid,
             day->fuelConsumed);
    SetPoint(points[HEAT_SPAN_FUEL_STOCK], day->year, day->day, day->fuelStockValid, day->fuelStock);
    SetPoint(points[HEAT_SPAN_STAFFING], day->year, day->day, day->staffingValid, day->workers);
    SetPoint(points[HEAT_SPAN_FACTOR], day->year, day->day, day->factorValid, day->factor * 100.0);
    return 0;
}

// How long the fuel lasts at the rate it has lately been burned. Both sides are per WORKDAY,
// the game's production period, so the answer is in workdays and says so.
#define RUNWAY_DAYS 7
struct FuelRunway { bool known, shared; double stock; double burned; double workdays; int days; };
static FuelRunway HeatFuelRunway(const HeatRenderBuilding* history)
{
    FuelRunway runway = {};
    for (int i = history->dayCount - 1; i >= 0 && runway.days < RUNWAY_DAYS; --i)
    {
        const HeatRenderDay* day = &history->days[i];
        if (day->fuelStockValid && !runway.known) { runway.known = true; runway.stock = day->fuelStock; }
        if (!day->fuelConsumedValid) continue;
        runway.burned += day->fuelConsumed;
        ++runway.days;
    }
    if (runway.days) runway.burned /= runway.days;
    const double shared = PanelSharedRunway(history->building, history->loadState);
    runway.shared = shared >= 0.0 && runway.burned > 0.0;
    runway.workdays = runway.shared ? shared : runway.burned > 0.0 ? runway.stock / runway.burned : 0.0;
    runway.known = runway.known && runway.days > 0 && _finite(runway.workdays);
    return runway;
}

static __declspec(noinline) void DrawHeatHistory(void* game, unsigned char* window)
{
    if (!g_statsRuntimeFeatures.heatRender || HeatHistoryCanaryTripped()) return;
    int type = 0;
    unsigned char* building = WindowBuilding(window, HEAT_PLANT_TYPE, HEAT_PLANT_TYPE, &type);
    if (!building) return;
    memset(&g_heatBuildingScratch, 0, sizeof(g_heatBuildingScratch));
    UtilityWindow view;
    if (!HeatHistoryCopyBuildingForPointer(building, &g_heatBuildingScratch) ||
        !ReadUtilityWindow(window, &view)) return;
    const HeatRenderBuilding* history = &g_heatBuildingScratch;
    if (history->dayCount < 0 || history->dayCount > HEAT_HISTORY_RENDER_DAYS ||
        history->span.count < 0 || history->span.count > HEAT_HISTORY_SPAN_FRAMES ||
        history->span.bucketWidth < 0) return;
    const float dpi = view.dpi;
    const bool tooltipsEnabled = g_statsRuntimeFeatures.heatTooltips != 0;
    const float tooltipScroll = TooltipBeginFrame(window, TT_DOMAIN_HEAT, tooltipsEnabled, NULL);

    const UtilityLane lanes[HEAT_SPAN_METRICS] = {
        { StatsText(STATS_TEXT_HEAT_GENERATED), StatsText(STATS_TEXT_GJ_PER_WORKDAY),
          TT_HEAT_GENERATED, StatsText(STATS_TEXT_THROUGHPUT), { 0.36f, 0.08f, 0.015f, 1.0f } },
        { StatsText(STATS_TEXT_FUEL_CONSUMED), StatsText(STATS_TEXT_TONNES_PER_WORKDAY),
          TT_HEAT_FUEL_CONSUMED, NULL, { 0.12f, 0.08f, 0.025f, 1.0f } },
        // Raw record capacity matched the big coal plant, but small/incinerator
        // definitions remain unvalidated. Keep it out of product UI for now.
        { StatsText(STATS_TEXT_FUEL_STOCK), StatsText(STATS_TEXT_TONNES),
          TT_HEAT_FUEL_STOCK, StatsText(STATS_TEXT_FUEL_STORAGE), { 0.04f, 0.12f, 0.18f, 1.0f } },
        // The neighboring vanilla row has present / player limit (max definition).
        // H-1 does not collect the mutable player limit, so show present alone.
        { StatsText(STATS_TEXT_WORKERS_PRESENT), StatsText(STATS_TEXT_WORKERS),
          TT_HEAT_WORKERS_PRESENT, StatsText(STATS_TEXT_STAFFING_FACTOR),
          { 0.04f, 0.17f, 0.07f, 1.0f } },
        { StatsText(STATS_TEXT_PRODUCTION_FACTOR), L"%", TT_HEAT_PRODUCTION_FACTOR, NULL,
          { 0.17f, 0.05f, 0.17f, 1.0f } },
    };
    UtilityPanel panel = {};
    panel.fill = FillHeatFrame;
    panel.history = history;
    panel.dayCount = history->dayCount;
    panel.ring = RingOf(&history->span);

    // The compact trace beside the game's own rows: everything there is, whatever the
    // selection below, because it is what an unopened panel shows.
    const bool allSpan = RingGoesBackFurther(history->span.count, history->span.durableStartOrdinal,
                                             history->dayCount, history->days[0].year,
                                             history->days[0].day);
    const int allCount = FillUtilityFrames(&panel, allSpan);
    double compactMaximum = 0.0;
    for (int i = 0; i < allCount; ++i)
        if (g_utilitySeriesScratch[0][i].present && g_utilitySeriesScratch[0][i].quantity > compactMaximum)
            compactMaximum = g_utilitySeriesScratch[0][i].quantity;
    float width = StatsSampleRange(window + W_WIDTH, sizeof(float)) ? *(float*)(window + W_WIDTH) : 0.0f;
    float right = _finite(width) && width > dpi * 200.0f && width < dpi * 3000.0f
        ? view.baseX + width - dpi * 130.0f : view.baseX + dpi * 552.0f;
    float plotWidth = dpi * 130.0f;
    float plotX = right - plotWidth;
    float chartY = view.baseY + dpi * 55.0f;
    float plotY = chartY + dpi * 30.0f;
    PanelHeading(view.font, plotX, chartY, plotWidth, dpi * 25, dpi, StatsText(STATS_TEXT_HEAT_GENERATED));
    TooltipHitTest(TT_DOMAIN_HEAT, TT_HEAT_GENERATED, NULL,
                   plotX, chartY - dpi * 4.0f, plotX + plotWidth, plotY + dpi * 44.0f);
    if (allCount < 2)
        PrintText(view.font, plotX, chartY + dpi * 38.0f, PANEL_DATA_COLOUR,
                  StatsText(STATS_TEXT_COLLECTING));
    else if (!DrawGraphSegments(g_utilitySeriesScratch[0], allCount, plotX, plotY,
                                plotWidth, dpi * 44.0f, dpi, 0.0, compactMaximum,
                                &lanes[0].color, 3.25f, false, 0.0f))
        PrintText(view.font, plotX, chartY + dpi * 38.0f, PANEL_DATA_COLOUR,
                  StatsText(STATS_TEXT_HISTORY_UNAVAILABLE));
    else
    {
        // DrawUtilityPanel can select a different period and refill this scratch below.
        if (allSpan) TooltipSetRange(panel.ring.width, panel.ring.first, panel.ring.last);
        TooltipHitPoint(g_utilitySeriesScratch[0], allCount, plotX, plotY, plotWidth,
                        dpi * 44.0f, dpi, lanes[0].unit, SPARK_PRECISION);
    }

    float newBottom = chartY + dpi * 80.0f;
    if (g_statsRuntimeFeatures.fullChart)
    {
        wchar_t summary[192] = {};
        FuelRunway runway = HeatFuelRunway(history);
        if (runway.known && runway.shared)
            StatsFormat(summary, _countof(summary), STATS_TEXT_RUNWAY_SHARED, TextNumber(runway.workdays, 2));
        else if (runway.known && runway.burned > 0.0)
            StatsFormat(summary, sizeof(summary) / sizeof(summary[0]), STATS_TEXT_RUNWAY,
                        TextNumber(runway.workdays, runway.workdays < 10.0 ? 1 : 0),
                        TextNumber(runway.stock, 1), TextNumber(runway.burned, 1));
        else if (runway.known)
            StatsFormat(summary, sizeof(summary) / sizeof(summary[0]), STATS_TEXT_RUNWAY_IDLE,
                        TextNumber(runway.stock, 1), TextNumber(runway.days));
        panel.tooltipDomain = TT_DOMAIN_HEAT;
        panel.interactionDomain = 9; // 4 is a station's service section, whose ids start at 1 too
        panel.loadState = history->loadState;
        panel.logicalId = history->logicalId;
        panel.generation = history->generation;
        panel.title = StatsText(STATS_TEXT_HEATING_HISTORY);
        panel.summary = summary;
        panel.summaryKey = TT_HEAT_RUNWAY;
        panel.summaryColour = runway.burned > 0.0 && runway.workdays < 3.0
            ? PANEL_LABEL_COLOUR : PANEL_DATA_COLOUR;
        panel.lanes = lanes;
        panel.laneCount = HEAT_SPAN_METRICS;
        newBottom = DrawUtilityPanel(game, window, &panel, view.font, view.baseX, view.bottom, dpi);
        GrowWindow(window, view.bottom, newBottom);
    }
    TooltipProbe("heat", window, TT_DOMAIN_HEAT, history->logicalId, tooltipsEnabled);
    TooltipEndFrame(window, dpi, view.font, newBottom, tooltipScroll);
}
#endif

#if STATS_FEAT_WATER
static WaterRenderBuilding g_waterBuildingScratch;
static volatile LONG g_waterRenderEnabled = 1;
static_assert(WATER_HISTORY_RENDER_DAYS <= UTILITY_FRAMES && WATER_METRICS <= UTILITY_LANES,
              "water outgrew the utility scratch");

static int FillWaterFrame(const void* source, bool span, int frame, RenderDay* const* points)
{
    const WaterRenderBuilding* history = (const WaterRenderBuilding*)source;
    if (span)
    {
        const HeatSpanBucket* bucket = &history->span.buckets[frame];
        for (int lane = 0; lane < WATER_METRICS; ++lane)
        {
            double value = 0.0;
            int observedDays = 0;
            if (!WaterSpanValue(bucket, lane, &value, NULL, &observedDays)) observedDays = 0;
            SetPoint(points[lane], bucket->year, bucket->day, observedDays,
                     lane == WATER_METRIC_PRODUCTIVITY ? value * 100.0 : value);
        }
        return bucket->lastOrdinal;
    }
    const WaterRenderDay* day = &history->days[frame];
    SetPoint(points[WATER_METRIC_RATE], day->year, day->day, day->rateValid, day->rateM3PerDay);
    SetPoint(points[WATER_METRIC_WORKERS], day->year, day->day, day->staffingValid, day->workers);
    SetPoint(points[WATER_METRIC_PRODUCTIVITY], day->year, day->day, day->productivityValid,
             day->productivity * 100.0);
    return 0;
}

// Everything goes below the game's own rows. Nothing is drawn beside them: a treatment plant's
// window has rows there that a factory's does not.
static __declspec(noinline) void DrawWaterHistory(void* game, unsigned char* window)
{
    if (!g_statsRuntimeFeatures.water || !g_statsRuntimeFeatures.fullChart) return;
    int type = 0;
    unsigned char* building = WindowBuilding(window, WATER_TREATMENT_TYPE_97,
                                             WATER_TREATMENT_TYPE_98, &type);
    UtilityWindow view;
    if (!building || !ReadUtilityWindow(window, &view)) return;
    const float dpi = view.dpi;
    const bool sewage = type == WATER_TREATMENT_TYPE_98;
    const wchar_t* title = StatsText(sewage ? STATS_TEXT_SEWAGE_HISTORY : STATS_TEXT_WATER_HISTORY);
    WaterRenderBuilding* history = &g_waterBuildingScratch;
    memset(history, 0, sizeof(*history));
    bool found = WaterHistoryCopyBuildingForPointer(building, history) &&
        history->treatmentKind == type &&
        history->dayCount >= 0 && history->dayCount <= WATER_HISTORY_RENDER_DAYS &&
        history->span.count >= 0 && history->span.count <= HEAT_HISTORY_SPAN_FRAMES &&
        history->span.bucketWidth >= 0;
    double latest = 0.0, total = 0.0;
    int recorded = 0;
    // The last month or so. The daily tail is longer than that, for the date controls.
    for (int i = history->dayCount > 32 ? history->dayCount - 32 : 0; found && i < history->dayCount; ++i)
        if (history->days[i].rateValid)
        {
            latest = history->days[i].rateM3PerDay;
            total += latest;
            ++recorded;
        }
    if (!found || (!recorded && history->span.count < 2))
    {
        const float x = view.baseX + dpi * 30.0f, y = view.bottom + dpi * 20.0f;
        PanelHeading(view.font, x, y - dpi, dpi * 522, dpi * 24, dpi, title);
        PrintText(view.font, x, y + dpi * 25.0f, PANEL_DATA_COLOUR, StatsText(STATS_TEXT_COLLECTING));
        GrowWindow(window, view.bottom, y + dpi * 55.0f);
        return;
    }
    const bool tooltipsEnabled = g_statsRuntimeFeatures.waterTooltips != 0;
    const float tooltipScroll = TooltipBeginFrame(window, TT_DOMAIN_WATER, tooltipsEnabled, NULL);
    const wchar_t* perDay = StatsText(STATS_TEXT_M3_PER_DAY);
    const UtilityLane lanes[WATER_METRICS] = {
        { StatsText(sewage ? STATS_TEXT_SEWAGE_PROCESSED : STATS_TEXT_WATER_PROCESSED), perDay,
          TT_WATER_PROCESSED, NULL, { 0.045f, 0.24f, 0.39f, 1.0f } },
        { StatsText(STATS_TEXT_WORKERS_PRESENT), StatsText(STATS_TEXT_WORKERS),
          TT_WATER_WORKERS, StatsText(STATS_TEXT_STAFFING_FACTOR), { 0.04f, 0.17f, 0.07f, 1.0f } },
        { StatsText(STATS_TEXT_PRODUCTION_FACTOR), L"%", TT_WATER_FACTOR, NULL,
          { 0.17f, 0.05f, 0.17f, 1.0f } },
    };
    wchar_t summary[192] = {};
    if (recorded)
        StatsFormat(summary, sizeof(summary) / sizeof(summary[0]), STATS_TEXT_WATER_SUMMARY,
                    TextNumber(latest, 1), TextNumber(recorded), TextNumber(total / recorded, 1));
    UtilityPanel panel = {};
    panel.tooltipDomain = TT_DOMAIN_WATER;
    panel.interactionDomain = 10;
    panel.loadState = history->loadState;
    panel.logicalId = history->logicalId;
    panel.generation = history->generation;
    panel.title = title;
    panel.summary = summary;
    panel.summaryColour = PANEL_DATA_COLOUR;
    panel.summaryKey = TT_WATER_PROCESSED;
    panel.lanes = lanes;
    panel.laneCount = WATER_METRICS;
    panel.fill = FillWaterFrame;
    panel.history = history;
    panel.dayCount = history->dayCount;
    panel.ring = RingOf(&history->span);
    float newBottom = DrawUtilityPanel(game, window, &panel, view.font, view.baseX, view.bottom, dpi);
    GrowWindow(window, view.bottom, newBottom);
    TooltipProbe("water", window, TT_DOMAIN_WATER, history->logicalId, tooltipsEnabled);
    TooltipEndFrame(window, dpi, view.font, newBottom, tooltipScroll);
}
#endif

// --- The families of panel_families.h ----------------------------------------------
static LaneRenderBuilding g_laneBuildingScratch;
static volatile LONG g_familyRenderEnabled[PANEL_FAMILIES] = { 1, 1, 1, 1, 1, 1, 1, 1 };
static_assert(TT_DOMAIN_POWER + PANEL_FAMILIES == TT_DOMAIN_COUNT, "a family has no tooltip domain");
static_assert(LANE_RENDER_DAYS <= UTILITY_FRAMES && LANE_SPAN_FRAMES <= UTILITY_FRAMES &&
              LANE_MAX_METRICS <= UTILITY_LANES, "a lane outgrew the utility scratch");

struct LanePanelSource
{
    const LaneHistory* history;
    UtilityLane lanes[UTILITY_LANES];
    int laneCount;
    int fullMetric; // the full and the part loads, or 0 and 0
    int partMetric;
};

static bool LaneFrameValue(const LaneHistory* history, bool span, int frame, int metric,
                           double* quantity, double* capacity, int* days)
{
    if (span) return LaneSpanAverage(&history->span.buckets[frame], metric, quantity, capacity, days);
    const LaneValue* value = &history->days[frame].values[metric];
    *quantity = value->quantity;
    *capacity = value->capacity;
    *days = 1;
    return value->quantity >= 0.0f;
}

// Of the vehicles out whose load could be told. Unknown when there were none.
static void SplitOf(const LaneHistory* history, bool span, int frame, int fullMetric, int partMetric,
                    LoadSplit* split)
{
    double full = 0.0, fullOf = 0.0, part = 0.0, partOf = 0.0;
    int days = 0;
    split->known = LaneFrameValue(history, span, frame, fullMetric, &full, &fullOf, &days) &&
                   LaneFrameValue(history, span, frame, partMetric, &part, &partOf, &days) &&
                   fullOf > 0.0 && partOf > 0.0;
    split->full = split->known ? full / fullOf : 0.0;
    split->part = split->known ? part / partOf : 0.0;
}

static int FillLaneFrame(const void* source, bool span, int frame, RenderDay* const* points)
{
    const LanePanelSource* panel = (const LanePanelSource*)source;
    const LaneSpanBucket* bucket = &panel->history->span.buckets[frame];
    const int year = span ? bucket->year : panel->history->days[frame].year;
    const int day = span ? bucket->day : panel->history->days[frame].day;
    for (int i = 0; i < panel->laneCount; ++i)
    {
        const UtilityLane* lane = &panel->lanes[i];
        double quantity = 0.0, capacity = 0.0;
        int days = 0;
        if (!LaneFrameValue(panel->history, span, frame, lane->metric, &quantity, &capacity, &days)) days = 0;
        if (lane->ofSome && !(capacity > 0.0)) days = 0; // none of them out of none
        if (lane->ratio && days && !(capacity > 0.0)) days = 0; // a share of nothing
        else if (lane->ratio && days) quantity /= capacity;
        SetPoint(points[i], year, day, days, lane->percent ? quantity * 100.0 : quantity);
        g_utilityCapacityScratch[i][frame] = capacity;
        if (!lane->shareMetric) continue;
        if (!LaneFrameValue(panel->history, span, frame, lane->shareMetric, &quantity, &capacity, &days)) days = 0;
        SetPoint(&g_utilityShareScratch[i][frame], year, day, days, quantity);
    }
    if (panel->fullMetric)
        SplitOf(panel->history, span, frame, panel->fullMetric, panel->partMetric, &g_utilitySplitScratch[frame]);
    return span ? bucket->lastOrdinal : 0;
}

// Whether any day on record measured this. A plant without fuel has no fuel lanes.
static bool LaneHasMetric(const LaneHistory* history, int metric)
{
    for (int i = 0; i < history->span.count; ++i)
        if (history->span.buckets[i].values[metric].days) return true;
    return false;
}

// Whether there was ever anything for it to be a share of.
static bool LaneHasCapacity(const LaneHistory* history, int metric)
{
    for (int i = 0; i < history->span.count; ++i)
        if (history->span.buckets[i].values[metric].capacity > 0.0) return true;
    return false;
}

static UtilityLane* AddLane(LanePanelSource* panel, int metric, StatsTextId label, StatsTextId unit,
                            const char* tooltipKey, C3DColor color)
{
    if (!LaneHasMetric(panel->history, metric) || panel->laneCount >= UTILITY_LANES) return NULL;
    UtilityLane* lane = &panel->lanes[panel->laneCount++];
    memset(lane, 0, sizeof(*lane));
    lane->label = StatsText(label);
    lane->unit = StatsText(unit);
    lane->tooltipKey = tooltipKey;
    lane->color = color;
    lane->metric = metric;
    return lane;
}

// The newest day that measured `metric`, or NULL.
static const LaneDay* LatestDay(const LaneHistory* history, int metric)
{
    for (int i = history->dayCount - 1; i >= 0; --i)
        if (history->days[i].values[metric].quantity >= 0.0f) return &history->days[i];
    return NULL;
}

// The mean over the newest `limit` days that measured `metric`. Returns how many there were.
static int RecentMean(const LaneHistory* history, int metric, int limit, double* mean)
{
    double total = 0.0;
    int days = 0;
    for (int i = history->dayCount - 1; i >= 0 && days < limit; --i)
        if (history->days[i].values[metric].quantity >= 0.0f)
        {
            total += history->days[i].values[metric].quantity;
            ++days;
        }
    *mean = days ? total / days : 0.0;
    return days;
}

#define SUMMARY_DAYS 30
#define SUMMARY_CAPACITY 192
static const StatsTextId kGoodNames[SERVICE_GOODS] = {
    STATS_TEXT_GOOD_FOOD, STATS_TEXT_GOOD_MEAT, STATS_TEXT_GOOD_CLOTHES,
    STATS_TEXT_GOOD_ELECTRONICS, STATS_TEXT_GOOD_ALCOHOL,
};

// True when the line is a warning.
static bool PowerSummary(const LaneRenderBuilding* plant, wchar_t* summary)
{
    const LaneHistory* history = &plant->history;
    double burned = 0.0, mean = 0.0;
    const int burnDays = RecentMean(history, POWER_FUEL, 7, &burned);
    const LaneDay* stockDay = LatestDay(history, POWER_FUEL_STOCK);
    if (burnDays && stockDay)
    {
        const double shared = PanelSharedRunway(plant->building, plant->loadState);
        if (shared >= 0.0 && burned > 0.0)
        {
            StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_RUNWAY_SHARED, TextNumber(shared, 2));
            return shared < 3.0;
        }
        const double stock = stockDay->values[POWER_FUEL_STOCK].quantity;
        const double workdays = burned > 0.0 ? stock / burned : 0.0;
        if (burned > 0.0)
            StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_RUNWAY,
                        TextNumber(workdays, workdays < 10.0 ? 1 : 0), FineNumber(stock),
                        FineNumber(burned));
        else
            StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_RUNWAY_IDLE, FineNumber(stock),
                        TextNumber(burnDays));
        return burned > 0.0 && workdays < 3.0;
    }
    const LaneDay* latest = LatestDay(history, POWER_ELECTRICITY);
    const int days = RecentMean(history, POWER_ELECTRICITY, SUMMARY_DAYS, &mean);
    if (latest)
        StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_POWER_SUMMARY,
                    TextNumber(latest->values[POWER_ELECTRICITY].quantity, 1), TextNumber(days),
                    TextNumber(mean, 1));
    return false;
}

static bool ServiceSummary(const LaneHistory* history, wchar_t* summary)
{
    // What a shop is asked first: did it have the goods.
    int worst = -1, days = 0;
    double gone = 0.0;
    for (int good = 0; good < SERVICE_GOODS; ++good)
    {
        double mean = 0.0;
        const int measured = RecentMean(history, SERVICE_EMPTY + good, SUMMARY_DAYS, &mean);
        if (!measured || (worst >= 0 && mean <= gone)) continue;
        worst = good; days = measured; gone = mean;
    }
    wchar_t percent[16];
    if (worst >= 0 && gone > 0.0)
        StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_GOODS_MOST_GONE, StatsText(kGoodNames[worst]),
                    ShareText(gone, false, percent), TextNumber(days));
    else if (worst >= 0)
        StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_GOODS_NEVER_GONE, TextNumber(days));
    else if (const LaneDay* latest = LatestDay(history, SERVICE_SERVED))
        StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_SERVICE_SUMMARY,
                    TextNumber(latest->values[SERVICE_SERVED].quantity, 1),
                    TextNumber(latest->values[SERVICE_SERVED].capacity, 0),
                    TextNumber(latest->values[SERVICE_WAITING].quantity < 0.0f
                               ? 0.0 : latest->values[SERVICE_WAITING].quantity, 1));
    return gone > 0.0;
}

static bool FarmSummary(const LaneHistory* history, wchar_t* summary)
{
    const LaneDay* latest = LatestDay(history, FARM_STORE);
    if (!latest) return false;
    const LaneValue* store = &latest->values[FARM_STORE];
    const float fields = latest->values[FARM_IN_FIELDS].quantity;
    StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_FARM_SUMMARY, TextNumber(store->quantity, 1),
                TextNumber(store->capacity, 0), fields < 0.0f ? L"-" : TextNumber(fields, 1).text);
    return false;
}

// First what stops an office without a word from the game, then what it is for, then how it does.
static bool OfficeSummary(const LaneHistory* history, bool trains, wchar_t* summary, const char** key)
{
    const LaneDay* latest = LatestDay(history, OFFICE_OUT);
    if (!latest) return false;
    const LaneValue* values = latest->values;
    wchar_t percent[16] = L"-";
    if (values[OFFICE_PARKED_LADEN].quantity >= 0.05f)
    {
        StatsFormat(summary, SUMMARY_CAPACITY, trains ? STATS_TEXT_RAIL_SUMMARY_PARKED : STATS_TEXT_OFFICE_SUMMARY_PARKED,
                    TextNumber(values[OFFICE_PARKED_LADEN].quantity, 1),
                    TextNumber(values[OFFICE_PARKED_LADEN].capacity, 0));
        *key = trains ? TT_RAIL_PARKED : TT_OFFICE_PARKED;
        return true;
    }
    if (values[OFFICE_ANY_GONE].quantity > 0.0f)
    {
        StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_OFFICE_SUMMARY_GONE,
                    ShareText(values[OFFICE_ANY_GONE].quantity, false, percent),
                    FineNumber(values[OFFICE_GONE].quantity), TextNumber(values[OFFICE_GONE].capacity, 0));
        *key = TT_OFFICE_ANY_GONE;
        return true;
    }
    const LaneValue* laden = &values[OFFICE_LADEN];
    StatsFormat(summary, SUMMARY_CAPACITY, trains ? STATS_TEXT_RAIL_SUMMARY : STATS_TEXT_OFFICE_SUMMARY,
                TextNumber(values[OFFICE_OUT].quantity, 1), TextNumber(values[OFFICE_OUT].capacity, 0),
                laden->capacity > 0.0f ? ShareText(laden->quantity / laden->capacity, false, percent) : percent);
    return false;
}

// First whether it overflows, then what comes and goes.
static bool StandSummary(const LaneHistory* history, wchar_t* summary, const char** key)
{
    const LaneDay* latest = LatestDay(history, STAND_STORED);
    if (!latest) return false;
    const LaneValue* values = latest->values;
    const wchar_t unknown[] = L"-";
    const TextNumber generated = FineNumber(values[STAND_GENERATED].quantity),
                     collected = FineNumber(values[STAND_COLLECTED].quantity);
    const wchar_t* added = values[STAND_GENERATED].quantity < 0.0f ? unknown : generated.text;
    const bool all = values[STAND_FULL].quantity > 0.0f;
    wchar_t percent[16] = L"-";
    if (all || values[STAND_SOME_FULL].quantity > 0.0f)
    {
        StatsFormat(summary, SUMMARY_CAPACITY, all ? STATS_TEXT_STAND_SUMMARY_FULL : STATS_TEXT_STAND_SUMMARY_SOME_FULL,
                    ShareText(values[all ? STAND_FULL : STAND_SOME_FULL].quantity, false, percent), added);
        *key = all ? TT_TRASH_FULL : TT_TRASH_SOME_FULL;
        return true;
    }
    const LaneValue* stored = &values[STAND_STORED];
    StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_STAND_SUMMARY, added,
                values[STAND_COLLECTED].quantity < 0.0f ? unknown : collected.text,
                stored->capacity > 0.0f ? ShareText(stored->quantity / stored->capacity, false, percent) : percent);
    return false;
}

static bool TechnicalSummary(const LaneHistory* history, wchar_t* summary, const char** key)
{
    const LaneDay* latest = LatestDay(history, TECH_OUT);
    if (!latest) return false;
    const LaneValue *parked = &latest->values[TECH_PARKED_LADEN], *out = &latest->values[TECH_OUT],
                    *laden = &latest->values[TECH_LADEN];
    if (parked->quantity >= 0.05f)
    {
        StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_TECHNICAL_SUMMARY_PARKED,
                    TextNumber(parked->quantity, 1), TextNumber(parked->capacity, 0));
        *key = TT_TECHNICAL_PARKED;
        return true;
    }
    wchar_t percent[16] = L"-";
    StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_TECHNICAL_SUMMARY, TextNumber(out->quantity, 1),
                TextNumber(out->capacity, 0),
                laden->capacity > 0.0f ? ShareText(laden->quantity / laden->capacity, false, percent) : percent);
    return false;
}

// Under the summary: how full the vehicles were, on the day it is about. Empty when that day has none
// whose load could be told, or was recorded before this was.
static void LoadsLine(const LaneDay* day, int fullMetric, int partMetric, StatsTextId format, wchar_t (&line)[160])
{
    const LaneValue* full = &day->values[fullMetric];
    const LaneValue* part = &day->values[partMetric];
    line[0] = 0;
    if (full->quantity < 0.0f || part->quantity < 0.0f || !(full->capacity > 0.0f) || !(part->capacity > 0.0f)) return;
    const LoadSplit split = { true, full->quantity / full->capacity, part->quantity / part->capacity };
    SplitText(&split, format, line);
}

// How many are out, and of what a construction office has besides haulers, only what it has.
static bool ConstructionSummary(const LaneHistory* history, wchar_t* summary)
{
    const LaneDay* latest = LatestDay(history, CONSTRUCTION_OUT);
    if (!latest) return false;
    const LaneValue* values = latest->values;
    const LaneValue* buses = &values[CONSTRUCTION_BUS_FILL];
    const LaneValue* mechanisms = &values[CONSTRUCTION_MECHANISMS_OUT];
    wchar_t part[96], percent[16];
    StatsFormat(summary, SUMMARY_CAPACITY, STATS_TEXT_CONSTRUCTION_SUMMARY,
                TextNumber(values[CONSTRUCTION_OUT].quantity, 1), TextNumber(values[CONSTRUCTION_OUT].capacity, 0));
    if (buses->capacity > 0.0f)
    {
        StatsFormat(part, sizeof(part) / sizeof(part[0]), STATS_TEXT_CONSTRUCTION_BUSES,
                    ShareText(buses->quantity / buses->capacity, false, percent));
        wcsncat_s(summary, SUMMARY_CAPACITY, part, _TRUNCATE);
    }
    if (mechanisms->capacity > 0.0f)
    {
        StatsFormat(part, sizeof(part) / sizeof(part[0]), STATS_TEXT_CONSTRUCTION_MECHANISMS,
                    TextNumber(mechanisms->quantity, 1), TextNumber(mechanisms->capacity, 0));
        wcsncat_s(summary, SUMMARY_CAPACITY, part, _TRUNCATE);
    }
    return false;
}

static void PowerLanes(LanePanelSource* panel)
{
    UtilityLane* lane = AddLane(panel, POWER_ELECTRICITY, STATS_TEXT_ELECTRICITY_GENERATED,
                                STATS_TEXT_MWH_PER_WORKDAY, TT_POWER_ELECTRICITY, { 0.52f, 0.33f, 0.02f, 1.0f });
    if (lane) lane->heading = StatsText(STATS_TEXT_THROUGHPUT);
    lane = AddLane(panel, POWER_FUEL, STATS_TEXT_FUEL_CONSUMED, STATS_TEXT_TONNES_PER_WORKDAY,
                   TT_POWER_FUEL, { 0.12f, 0.08f, 0.025f, 1.0f });
    if (lane) lane->fine = true;
    lane = AddLane(panel, POWER_FUEL_STOCK, STATS_TEXT_FUEL_STOCK, STATS_TEXT_TONNES, TT_POWER_STOCK,
                   { 0.04f, 0.12f, 0.18f, 1.0f });
    if (lane) { lane->fine = true; lane->heading = StatsText(STATS_TEXT_FUEL_STORAGE); }
    const int before = panel->laneCount;
    lane = AddLane(panel, POWER_STAFF, STATS_TEXT_WORKERS_PRESENT, STATS_TEXT_WORKERS, TT_POWER_STAFF,
                   { 0.04f, 0.17f, 0.07f, 1.0f });
    if (lane) lane->ofCapacity = true;
    lane = AddLane(panel, POWER_ENGINEERS, STATS_TEXT_ENGINEERS_PRESENT, STATS_TEXT_WORKERS, TT_POWER_STAFF,
                   { 0.045f, 0.24f, 0.39f, 1.0f });
    if (lane) lane->ofCapacity = true;
    lane = AddLane(panel, POWER_FACTOR, STATS_TEXT_PRODUCTION_FACTOR, STATS_TEXT_PERCENT, TT_POWER_FACTOR,
                   { 0.17f, 0.05f, 0.17f, 1.0f });
    if (lane) lane->percent = true;
    if (panel->laneCount > before) panel->lanes[before].heading = StatsText(STATS_TEXT_STAFFING_FACTOR);
}

static void ServiceLanes(LanePanelSource* panel, int type)
{
    static const C3DColor goods[SERVICE_GOODS] = {
        { 0.52f, 0.33f, 0.02f, 1.0f }, { 0.36f, 0.08f, 0.10f, 1.0f }, { 0.045f, 0.24f, 0.39f, 1.0f },
        { 0.04f, 0.12f, 0.18f, 1.0f }, { 0.17f, 0.05f, 0.17f, 1.0f },
    };
    for (int good = 0; good < SERVICE_GOODS; ++good)
    {
        const bool first = !panel->laneCount;
        UtilityLane* lane = AddLane(panel, SERVICE_STOCK + good, kGoodNames[good], STATS_TEXT_TONNES,
                                    TT_SERVICE_GOODS, goods[good]);
        if (!lane) continue;
        lane->shareMetric = SERVICE_EMPTY + good;
        lane->fine = true;
        if (first) lane->heading = StatsText(STATS_TEXT_GOODS_HEADING);
    }
    UtilityLane* lane = AddLane(panel, SERVICE_SERVED, STATS_TEXT_BEING_SERVED, STATS_TEXT_PEOPLE,
                                TT_SERVICE_SERVED, { 0.045f, 0.24f, 0.39f, 1.0f });
    if (lane) { lane->ofCapacity = true; lane->heading = StatsText(STATS_TEXT_VISITORS_HEADING); }
    AddLane(panel, SERVICE_WAITING, STATS_TEXT_WAITING, STATS_TEXT_PEOPLE, TT_SERVICE_WAITING,
            { 0.36f, 0.08f, 0.015f, 1.0f });
    const int before = panel->laneCount;
    lane = AddLane(panel, SERVICE_STAFF, STATS_TEXT_STAFF_PRESENT, STATS_TEXT_WORKERS, TT_SERVICE_STAFF,
                   { 0.04f, 0.17f, 0.07f, 1.0f });
    if (lane) lane->ofCapacity = true;
    lane = AddLane(panel, SERVICE_SPECIALISTS, type == PF_SCHOOL ? STATS_TEXT_TEACHERS_PRESENT
                                                                 : STATS_TEXT_DOCTORS_PRESENT,
                   STATS_TEXT_WORKERS, TT_SERVICE_SPECIALISTS, { 0.17f, 0.05f, 0.17f, 1.0f });
    if (lane) lane->ofCapacity = true;
    if (panel->laneCount > before) panel->lanes[before].heading = StatsText(STATS_TEXT_STAFF_HEADING);
}

static void FarmLanes(LanePanelSource* panel)
{
    UtilityLane* lane = AddLane(panel, FARM_STORE, STATS_TEXT_CROPS_IN_STORE, STATS_TEXT_TONNES,
                                TT_FARM_STORE, { 0.52f, 0.33f, 0.02f, 1.0f });
    if (lane) { lane->ofCapacity = true; lane->heading = StatsText(STATS_TEXT_CROPS_HEADING); }
    AddLane(panel, FARM_IN_FIELDS, STATS_TEXT_CROPS_IN_FIELDS, STATS_TEXT_TONNES, TT_FARM_FIELDS,
            { 0.36f, 0.08f, 0.015f, 1.0f });
    const int before = panel->laneCount;
    lane = AddLane(panel, FARM_GROWTH, STATS_TEXT_CROP_GROWTH, STATS_TEXT_PERCENT, TT_FARM_GROWTH,
                   { 0.04f, 0.17f, 0.07f, 1.0f });
    if (lane) lane->percent = true;
    lane = AddLane(panel, FARM_MACHINES_OUT, STATS_TEXT_MACHINES_OUT, STATS_TEXT_MACHINES, TT_FARM_MACHINES,
                   { 0.04f, 0.12f, 0.18f, 1.0f });
    if (lane) lane->ofCapacity = true;
    AddLane(panel, FARM_FIELD_WORKERS, STATS_TEXT_FIELD_WORKERS, STATS_TEXT_WORKERS, TT_FARM_WORKERS,
            { 0.17f, 0.05f, 0.17f, 1.0f });
    if (panel->laneCount > before) panel->lanes[before].heading = StatsText(STATS_TEXT_FIELDS_HEADING);
}

// A share of what there is on record. No lane where there never was any.
static UtilityLane* AddShareLane(LanePanelSource* panel, int metric, StatsTextId label, const char* tooltipKey,
                                 C3DColor color)
{
    UtilityLane* lane = LaneHasCapacity(panel->history, metric)
        ? AddLane(panel, metric, label, STATS_TEXT_PERCENT, tooltipKey, color) : NULL;
    if (lane) lane->percent = lane->ratio = true;
    return lane;
}

// How full those with cargo were, and how many of all were full and part loaded.
static void LoadLanes(LanePanelSource* panel, int load, const char* loadKey, int full, const char* fullKey,
                      int part, const char* partKey, StatsTextId label = STATS_TEXT_VEHICLE_LOAD)
{
    panel->fullMetric = full;
    panel->partMetric = part;
    UtilityLane* lane = AddShareLane(panel, load, label, loadKey, { 0.52f, 0.33f, 0.02f, 1.0f });
    if (lane) lane->split = true;
    lane = AddShareLane(panel, full, STATS_TEXT_FULL_LOADS, fullKey, { 0.04f, 0.17f, 0.07f, 1.0f });
    if (lane) lane->split = lane->splitCaption = true;
    lane = AddShareLane(panel, part, STATS_TEXT_PART_LOADS, partKey, { 0.36f, 0.08f, 0.10f, 1.0f });
    if (lane) lane->split = true;
}

static void ConstructionLanes(LanePanelSource* panel)
{
    UtilityLane* lane = AddLane(panel, CONSTRUCTION_OUT, STATS_TEXT_VEHICLES_OUT, STATS_TEXT_VEHICLES,
                                TT_CONSTRUCTION_OUT, { 0.04f, 0.12f, 0.18f, 1.0f });
    if (lane) { lane->ofCapacity = true; lane->heading = StatsText(STATS_TEXT_VEHICLES_HEADING); }
    int before = panel->laneCount;
    AddShareLane(panel, CONSTRUCTION_LADEN, STATS_TEXT_OUT_WITH_CARGO, TT_CONSTRUCTION_LADEN,
                 { 0.045f, 0.24f, 0.39f, 1.0f });
    LoadLanes(panel, CONSTRUCTION_LOAD, TT_CONSTRUCTION_LOAD, CONSTRUCTION_FULL, TT_CONSTRUCTION_FULL,
              CONSTRUCTION_PART, TT_CONSTRUCTION_PART);
    if (panel->laneCount > before) panel->lanes[before].heading = StatsText(STATS_TEXT_HAULERS_HEADING);
    before = panel->laneCount;
    AddShareLane(panel, CONSTRUCTION_BUS_FILL, STATS_TEXT_BUS_SEATS, TT_CONSTRUCTION_BUSES,
                 { 0.17f, 0.05f, 0.17f, 1.0f });
    lane = LaneHasCapacity(panel->history, CONSTRUCTION_MECHANISMS_OUT)
        ? AddLane(panel, CONSTRUCTION_MECHANISMS_OUT, STATS_TEXT_MECHANISMS_OUT, STATS_TEXT_MECHANISMS,
                  TT_CONSTRUCTION_MECHANISMS, { 0.36f, 0.08f, 0.015f, 1.0f }) : NULL;
    if (lane) lane->ofCapacity = lane->ofSome = true;
    if (panel->laneCount > before) panel->lanes[before].heading = StatsText(STATS_TEXT_CREW_HEADING);
}

static void OfficeLanes(LanePanelSource* panel, bool trains)
{
    UtilityLane* lane = AddLane(panel, OFFICE_OUT, trains ? STATS_TEXT_TRAINS_OUT : STATS_TEXT_VEHICLES_OUT,
                                trains ? STATS_TEXT_TRAINS : STATS_TEXT_VEHICLES, trains ? TT_RAIL_OUT : TT_OFFICE_OUT,
                                { 0.04f, 0.12f, 0.18f, 1.0f });
    if (lane)
    {
        lane->ofCapacity = true;
        lane->heading = StatsText(trains ? STATS_TEXT_TRAINS_HEADING : STATS_TEXT_VEHICLES_HEADING);
    }
    AddShareLane(panel, OFFICE_LADEN, STATS_TEXT_OUT_WITH_CARGO, trains ? TT_RAIL_LADEN : TT_OFFICE_LADEN,
                 { 0.045f, 0.24f, 0.39f, 1.0f });
    LoadLanes(panel, OFFICE_LOAD, trains ? TT_RAIL_LOAD : TT_OFFICE_LOAD, OFFICE_FULL, trains ? TT_RAIL_FULL : TT_OFFICE_FULL,
              OFFICE_PART, trains ? TT_RAIL_PART : TT_OFFICE_PART, trains ? STATS_TEXT_TRAIN_LOAD : STATS_TEXT_VEHICLE_LOAD);
    lane = AddLane(panel, OFFICE_PARKED_LADEN, STATS_TEXT_PARKED_WITH_CARGO,
                   trains ? STATS_TEXT_WAGONS : STATS_TEXT_VEHICLES, trains ? TT_RAIL_PARKED : TT_OFFICE_PARKED,
                   { 0.62f, 0.02f, 0.02f, 1.0f });
    if (lane)
    {
        lane->ofCapacity = true;
        lane->ofSome = trains; // with every wagon under way the yard is empty, and says nothing
    }
    lane = AddLane(panel, OFFICE_GONE, STATS_TEXT_DESTINATIONS_OUT, STATS_TEXT_GOODS, TT_OFFICE_GONE,
                   { 0.36f, 0.08f, 0.015f, 1.0f });
    if (lane) { lane->ofCapacity = lane->fine = true; lane->heading = StatsText(STATS_TEXT_DESTINATIONS_HEADING); }
    lane = AddLane(panel, OFFICE_ANY_GONE, STATS_TEXT_TIME_OUT, STATS_TEXT_PERCENT, TT_OFFICE_ANY_GONE,
                   { 0.17f, 0.05f, 0.17f, 1.0f });
    if (lane) lane->percent = true;
}

static void StandLanes(LanePanelSource* panel)
{
    UtilityLane* lane = AddLane(panel, STAND_GENERATED, STATS_TEXT_TRASH_GENERATED, STATS_TEXT_TONNES_PER_WORKDAY,
                                TT_TRASH_GENERATED, { 0.36f, 0.08f, 0.015f, 1.0f });
    if (lane) { lane->fine = true; lane->heading = StatsText(STATS_TEXT_TRASH_HEADING); }
    lane = AddLane(panel, STAND_COLLECTED, STATS_TEXT_TRASH_COLLECTED, STATS_TEXT_TONNES_PER_WORKDAY,
                   TT_TRASH_COLLECTED, { 0.04f, 0.17f, 0.07f, 1.0f });
    if (lane) lane->fine = true;
    const int before = panel->laneCount;
    lane = AddLane(panel, STAND_STORED, STATS_TEXT_TRASH_STORED, STATS_TEXT_TONNES, TT_TRASH_STORED,
                   { 0.04f, 0.12f, 0.18f, 1.0f });
    if (lane) lane->ofCapacity = lane->fine = true;
    lane = AddLane(panel, STAND_FULL, STATS_TEXT_STAND_FULL, STATS_TEXT_PERCENT, TT_TRASH_FULL,
                   { 0.62f, 0.02f, 0.02f, 1.0f });
    if (lane) lane->percent = true;
    lane = AddLane(panel, STAND_SOME_FULL, STATS_TEXT_STAND_SOME_FULL, STATS_TEXT_PERCENT, TT_TRASH_SOME_FULL,
                   { 0.52f, 0.33f, 0.02f, 1.0f });
    if (lane) lane->percent = true;
    if (panel->laneCount > before) panel->lanes[before].heading = StatsText(STATS_TEXT_CONTAINERS_HEADING);
}

static void TechnicalLanes(LanePanelSource* panel)
{
    UtilityLane* lane = AddLane(panel, TECH_OUT, STATS_TEXT_VEHICLES_OUT, STATS_TEXT_VEHICLES, TT_TECHNICAL_OUT,
                                { 0.04f, 0.12f, 0.18f, 1.0f });
    if (lane) { lane->ofCapacity = true; lane->heading = StatsText(STATS_TEXT_VEHICLES_HEADING); }
    lane = LaneHasCapacity(panel->history, TECH_LADEN)
        ? AddLane(panel, TECH_LADEN, STATS_TEXT_OUT_WITH_LOAD, STATS_TEXT_PERCENT, TT_TECHNICAL_LADEN,
                  { 0.045f, 0.24f, 0.39f, 1.0f }) : NULL;
    if (lane) lane->percent = lane->ratio = true;
    // An office with nothing but snowploughs and water trucks has none that could be stuck.
    lane = LaneHasCapacity(panel->history, TECH_PARKED_LADEN)
        ? AddLane(panel, TECH_PARKED_LADEN, STATS_TEXT_PARKED_WITH_WASTE, STATS_TEXT_VEHICLES, TT_TECHNICAL_PARKED,
                  { 0.62f, 0.02f, 0.02f, 1.0f }) : NULL;
    if (lane) lane->ofCapacity = true;
}

static StatsTextId FamilyTitle(int type)
{
    switch (type)
    {
    case PF_POWER_PLANT: return STATS_TEXT_POWER_HISTORY;
    case PF_SHOP: return STATS_TEXT_SHOP_HISTORY;
    case PF_SCHOOL: return STATS_TEXT_SCHOOL_HISTORY;
    case PF_KINDERGARTEN: return STATS_TEXT_KINDERGARTEN_HISTORY;
    case PF_HOSPITAL: return STATS_TEXT_HOSPITAL_HISTORY;
    case PF_KINO: return STATS_TEXT_CULTURE_HISTORY;
    case PF_PUB: return STATS_TEXT_PUB_HISTORY;
    case PF_SPORT: return STATS_TEXT_SPORT_HISTORY;
    case PF_DISTRIBUTION: return STATS_TEXT_OFFICE_HISTORY;
    case PF_RAIL_DISTRIBUTION: return STATS_TEXT_RAIL_HISTORY;
    case PF_TRASH_STAND: return STATS_TEXT_TRASH_HISTORY;
    case PF_TECHNICAL: return STATS_TEXT_TECHNICAL_HISTORY;
    case PF_CONSTRUCTION: return STATS_TEXT_CONSTRUCTION_HISTORY;
    default: return STATS_TEXT_FARM_HISTORY;
    }
}

// --- The jobs of an office ----------------------------------------------------------------------
#define JOB_LIST 5 // routes named in the tooltip
#define JOB_LABEL 128

static bool (*g_settledLoad)(long long* loadState);
void StatsRenderSetSettledLoad(bool (*settledLoad)(long long* loadState))
{
    g_settledLoad = settledLoad;
    PanelFamilySetSettledLoad(settledLoad);
}

// The tickets of an office of the republic there is now. The lane they are kept in hears of a load only on
// the first tick after it, and until then would still tell those of the republic before.
static bool CurrentTickets(void* building, DoJobTicketSnapshot* office)
{
    long long now = 0;
    return g_statsRuntimeFeatures.doJobTickets && DoJobTicketsCopySnapshot(building, office) &&
           g_settledLoad && g_settledLoad(&now) && now && office->loadState == now;
}

// The route least full on average, of those whose trips could be weighed, or NULL.
static const DoJobTicket* LeastFullJob(const DoJobTicket* const* jobs, int count)
{
    const DoJobTicket* least = NULL;
    for (int i = 0; i < count; ++i)
        if (jobs[i]->loadSamples && (!least || jobs[i]->avgLoadRatio < least->avgLoadRatio)) least = jobs[i];
    return least;
}

// Of the button that opens the tickets in the dashboard. 0 where it would do nothing: the dashboard is
// off, refused or stood down, or the game's control that takes the click is.
static float JobButtonWidth(void* axisFont, float dpi)
{
    if (DashboardState() != 1 || InterlockedCompareExchange(&g_interactionEnabled, 0, 0) <= 0) return 0.0f;
    const float width = PanelWidth(axisFont, StatsText(STATS_TEXT_JOB_BUTTON), dpi) + dpi * 16.0f;
    return width > dpi * 30.0f ? width : dpi * 30.0f;
}

static void JobSource(const void* office, const DoJobTicket* job, wchar_t (&out)[JOB_LABEL])
{
    if (job->sourceCount <= 1)
    {
        DashboardJobLabel(office, job->sourceName, job->sourceX, job->sourceZ, out);
        return;
    }
    wchar_t count[16];
    _snwprintf_s(count, _countof(count), _TRUNCATE, L"%d%ls", job->sourceCount, job->moreSources ? L"+" : L"");
    StatsFormat(out, JOB_LABEL, STATS_TEXT_JOB_SOURCES, count);
}

// One line about the jobs of an office, and the list its tooltip has. Both stay empty when nothing is
// known of any. The line is one row: where the destination is too long for it, it is cut.
static void JobLines(unsigned char* building, void* axisFont, float room, float dpi, wchar_t* line, size_t lineCapacity,
                     wchar_t* list, size_t listCapacity)
{
    static DoJobTicketSnapshot office;
    line[0] = list[0] = 0;
    if (!CurrentTickets(building, &office) || !office.ticketCount) return;
    const DoJobTicket* jobs[JOB_TICKETS_PER_OFFICE];
    int count = 0, trips = 0;
    for (int pass = 0; pass < 2 && !count; ++pass) // the old ones only if there are no others
        for (int i = 0; i < office.ticketCount; ++i)
            if (pass || DoJobTicketIsRecent(&office.tickets[i], office.todayOrdinal))
            {
                int at = count++;
                for (; at && jobs[at - 1]->tripsCount < office.tickets[i].tripsCount; --at) jobs[at] = jobs[at - 1];
                jobs[at] = &office.tickets[i];
                trips += office.tickets[i].tripsCount;
            }
    wchar_t percent[16], source[JOB_LABEL], destination[JOB_LABEL], good[JOB_LABEL];
    const DoJobTicket* least = LeastFullJob(jobs, count);
    if (least)
    {
        DashboardJobLabel(building, least->destName, least->destX, least->destZ, destination);
        StatsResourceLabel(least->resourceName, good, JOB_LABEL);
        for (size_t kept = wcslen(destination);; --kept)
        {
            StatsFormat(line, lineCapacity, STATS_TEXT_JOB_ROUTES, TextNumber(count), destination, good,
                        ShareText(least->avgLoadRatio, false, percent), TextNumber(least->tripsCount));
            if (kept < 5 || PanelWidth(axisFont, line, dpi) <= room) break;
            if (kept > 4 && destination[kept - 5] >= 0xD800 && destination[kept - 5] <= 0xDBFF) --kept;
            wcscpy_s(destination + kept - 4, JOB_LABEL - (kept - 4), L"...");
        }
    }
    else StatsFormat(line, lineCapacity, STATS_TEXT_JOB_ROUTES_PLAIN, TextNumber(count), TextNumber(trips));
    // A clipped name must be in the hover list even when its ticket is less
    // busy than the first five. Put that exception first in a short window.
    bool inList = false;
    for (int i = 0; i < count && i < JOB_LIST; ++i) inList |= jobs[i] == least;
    if (least && !inList)
    {
        for (int i = JOB_LIST - 1; i > 0; --i) jobs[i] = jobs[i - 1];
        jobs[0] = least;
    }
    for (int i = 0; i < count && i < JOB_LIST; ++i)
    {
        const DoJobTicket* job = jobs[i];
        wchar_t part[3 * JOB_LABEL + 16];
        JobSource(building, job, source);
        DashboardJobLabel(building, job->destName, job->destX, job->destZ, destination);
        StatsResourceLabel(job->resourceName, good, JOB_LABEL);
        StatsFormat(part, sizeof(part) / sizeof(part[0]), STATS_TEXT_JOB_TICKET, destination, good, source);
        if (i) wcsncat_s(list, listCapacity, L"\n", _TRUNCATE);
        wcsncat_s(list, listCapacity, part, _TRUNCATE);
        wcsncat_s(list, listCapacity, L" ", _TRUNCATE);
        wchar_t numbers[256];
        StatsFormat(numbers, sizeof(numbers) / sizeof(numbers[0]), STATS_TEXT_JOB_TICKET_NUMBERS, TextNumber(job->tripsCount),
                    FineNumber(job->totalTons / job->tripsCount),
                    job->loadSamples ? ShareText(job->avgLoadRatio, false, percent) : L"-",
                    TextNumber(job->fullTrips), TextNumber(job->partTrips),
                    job->timedTrips ? FineNumber(job->totalRoundTripWorkdays / job->timedTrips).text : L"-");
        wcsncat_s(list, listCapacity, numbers, _TRUNCATE);
    }
}

// Of two routes in the dashboard: one still driven, then the one with more trips that were not full, which
// is where a vehicle is wasted, then the busier one.
static bool JobGoesBefore(const DoJobTicket* a, const DoJobTicket* b, long long todayOrdinal)
{
    const bool recent = DoJobTicketIsRecent(a, todayOrdinal);
    if (recent != DoJobTicketIsRecent(b, todayOrdinal)) return recent;
    if (a->partTrips != b->partTrips) return a->partTrips > b->partTrips;
    return a->tripsCount > b->tripsCount;
}

// The dashboard's drill-down (DashboardSetDrillDown): one line for each ticket of an office. The good stands
// with the figures, where it is not cut with a long destination.
int StatsJobTicketLine(void* building, int line, wchar_t* out, size_t capacity, const DoJobTicket** ticket)
{
    static DoJobTicketSnapshot office; // 20 KB, too much for the game's stack
    static const DoJobTicket* jobs[JOB_TICKETS_PER_OFFICE];
    static int count;
    if (ticket) *ticket = NULL;
    if (!out || !capacity) return -1;
    out[0] = 0;
    // Line 0 is asked for first, and the others of a frame are of the same copy.
    if (line <= 0 || !count || office.officeBuilding != building)
    {
        count = 0;
        if (!CurrentTickets(building, &office)) return -1;
        if (line < 0 && office.ticketCount) return office.ticketCount;
        for (int i = 0; i < office.ticketCount; ++i)
        {
            int at = count++;
            for (; at && JobGoesBefore(&office.tickets[i], jobs[at - 1], office.todayOrdinal); --at) jobs[at] = jobs[at - 1];
            jobs[at] = &office.tickets[i];
        }
    }
    if (!count) return -1; // an office that has delivered nothing yet
    if (line < 0 || line >= count) return count;
    const DoJobTicket* job = jobs[line];
    if (ticket) *ticket = job;
    wchar_t source[JOB_LABEL], destination[JOB_LABEL], good[JOB_LABEL], trips[JOB_LABEL + 32], numbers[256], percent[16];
    DashboardJobLabel(building, job->destName, job->destX, job->destZ, destination);
    StatsResourceLabel(job->resourceName, good, JOB_LABEL);
    StatsFormat(trips, sizeof(trips) / sizeof(trips[0]), job->tripsCount == 1 ? STATS_TEXT_JOB_ROW_TRIP : STATS_TEXT_JOB_ROW_TRIPS, good,
                TextNumber(job->tripsCount));
    // Delimit the cells independently of translated punctuation. Keep the
    // unrounded ratio for the gauge's thresholds (84.9% is not a full load).
    _snwprintf_s(numbers, 256, _TRUNCATE, L"%ls\t%ls\t%ls%ls\t%d / %d\t%ls\t%.9g", trips,
        FineNumber(job->totalTons / job->tripsCount).text,
        job->loadSamples ? ShareText(job->avgLoadRatio, false, percent) : L"-", job->loadSamples ? L"%" : L"",
        (int)job->fullTrips, (int)job->partTrips,
        job->timedTrips ? FineNumber(job->totalRoundTripWorkdays / job->timedTrips).text : L"-",
        job->loadSamples ? job->avgLoadRatio : -1.0);
    // Everything after the newline belongs to the hover box, never the compact row.
    wchar_t when[96], hint[320], from[JOB_LABEL + 32];
    JobSource(building, job, source);
    StatsFormat(from, _countof(from), STATS_TEXT_JOB_ROW_ROUTE, source);
    FormatOrdinalDate(job->lastDeliveredOrdinal, when, 96);
    StatsFormat(hint, 320, STATS_TEXT_JOB_ROW_HINT, when);
    _snwprintf_s(out, capacity, _TRUNCATE, L"%ls\t%ls\n%ls\n%ls", destination, numbers, from, hint);
    return count;
}

static bool ValidLaneHistory(const LaneHistory* history)
{
    return history->dayCount >= 0 && history->dayCount <= LANE_RENDER_DAYS && history->span.count >= 0 &&
           history->span.count <= LANE_SPAN_FRAMES && history->span.width >= 0;
}

// This is live, even when the point under the mouse belongs to a past year.
static void StuckTooltip(int family, void* building)
{
    const char* key = family == PANEL_FAMILY_DISTRIBUTION ? TT_OFFICE_PARKED
                    : family == PANEL_FAMILY_RAIL_OFFICE ? TT_RAIL_PARKED
                    : family == PANEL_FAMILY_TECHNICAL ? TT_TECHNICAL_PARKED : NULL;
    if (!key || !g_ttFrameEnabled || !g_ttHave || strcmp(g_ttKey, key) != 0) return;
    static PanelStuckVehicle vehicles[PANEL_STUCK_LIMIT];
    const int count = PanelFamilyCopyStuckVehicles(family, building, vehicles, PANEL_STUCK_LIMIT);
    if (!count) return;
    static wchar_t list[sizeof(g_ttList) / sizeof(g_ttList[0])];
    list[0] = 0;
    for (int i = 0; i < count; ++i)
    {
        PanelStuckVehicle* vehicle = &vehicles[i];
        wchar_t good[96], row[512];
        StatsResourceLabel(vehicle->resourceName, good, 96);
        StatsFormat(row, _countof(row), STATS_TEXT_STUCK_VEHICLE, vehicle->vehicleName, FineNumber(vehicle->tons), good);
        if (i) wcsncat_s(list, _countof(list), L"\n", _TRUNCATE);
        wcsncat_s(list, _countof(list), row, _TRUNCATE);
    }
    TooltipNote(key, StatsText(STATS_TEXT_STUCK_NOW));
    TooltipList(key, list);
}

// Current shortage locations, not the (possibly archived) point under the
// cursor. Read the bounded snapshot only on a relevant hover; no names persist.
static void EmptyTargetsTooltip(int family, void* building)
{
    if (!g_ttFrameEnabled || !g_ttHave ||
        (strcmp(g_ttKey, TT_OFFICE_GONE) && strcmp(g_ttKey, TT_OFFICE_ANY_GONE))) return;
    static PanelEmptyTarget targets[PANEL_EMPTY_LIMIT];
    int stock = 0;
    const int count = PanelFamilyCopyEmptyTargets(family, building, targets, PANEL_EMPTY_LIMIT, &stock);
    if (count <= 0) return;
    TooltipNote(g_ttKey, StatsText(STATS_TEXT_EMPTY_NOW));
    static wchar_t list[_countof(g_ttList)];
    list[0] = 0;
    if (stock) wcsncpy_s(list, _countof(list), StatsText(STATS_TEXT_EMPTY_STOCK), _TRUNCATE);
    for (int i = 0; i < count; ++i)
    {
        if (list[0]) wcsncat_s(list, _countof(list), L"\n", _TRUNCATE);
        wcsncat_s(list, _countof(list), targets[i].targetBuildingName, _TRUNCATE);
        wcsncat_s(list, _countof(list), L": ", _TRUNCATE);
        wcsncat_s(list, _countof(list), targets[i].resourceName, _TRUNCATE);
    }
    TooltipList(g_ttKey, list);
}

// Below the game's own rows, whatever the building.
static __declspec(noinline) void DrawFamilyPanel(void* game, unsigned char* window, int family, unsigned char* building, int type)
{
    UtilityWindow view;
    if (!g_statsRuntimeFeatures.fullChart || !ReadUtilityWindow(window, &view)) return;
    const float dpi = view.dpi, maximumGrowth = STATS_STATION_MAX_GROW;
    const wchar_t* title = StatsText(FamilyTitle(type));
    LaneRenderBuilding* found = &g_laneBuildingScratch;
    static LanePanelSource source;
    memset(&source, 0, sizeof(source));
    source.history = &found->history;
    if (LaneCopyBuilding(PanelFamilyLane(family), building, found) && found->type == type &&
        ValidLaneHistory(&found->history))
    {
        if (family == PANEL_FAMILY_POWER) PowerLanes(&source);
        else if (family == PANEL_FAMILY_SERVICES) ServiceLanes(&source, type);
        else if (family == PANEL_FAMILY_FARMS) FarmLanes(&source);
        else if (family == PANEL_FAMILY_DISTRIBUTION) OfficeLanes(&source, false);
        else if (family == PANEL_FAMILY_RAIL_OFFICE) OfficeLanes(&source, true);
        else if (family == PANEL_FAMILY_TRASH_STANDS) StandLanes(&source);
        else if (family == PANEL_FAMILY_TECHNICAL) TechnicalLanes(&source);
        else ConstructionLanes(&source);
    }
    if (!source.laneCount)
    {
        const float x = view.baseX + dpi * 30.0f, y = view.bottom + dpi * 20.0f;
        PanelHeading(view.font, x, y - dpi, dpi * 522, dpi * 24, dpi, title);
        PrintText(view.font, x, y + dpi * 25.0f, PANEL_DATA_COLOUR, StatsText(STATS_TEXT_COLLECTING));
        GrowWindow(window, view.bottom, y + dpi * 55.0f, maximumGrowth);
        return;
    }
    const int domain = TT_DOMAIN_POWER + family;
    const bool tooltipsEnabled = (family == PANEL_FAMILY_POWER ? g_statsRuntimeFeatures.powerTooltips
        : family == PANEL_FAMILY_SERVICES ? g_statsRuntimeFeatures.serviceTooltips
        : family == PANEL_FAMILY_FARMS ? g_statsRuntimeFeatures.farmTooltips
        : family == PANEL_FAMILY_DISTRIBUTION ? g_statsRuntimeFeatures.distributionTooltips
        : family == PANEL_FAMILY_TRASH_STANDS ? g_statsRuntimeFeatures.trashTooltips
        : family == PANEL_FAMILY_TECHNICAL ? g_statsRuntimeFeatures.technicalTooltips
        : family == PANEL_FAMILY_RAIL_OFFICE ? g_statsRuntimeFeatures.railTooltips
                                           : g_statsRuntimeFeatures.constructionTooltips) != 0;
    const float tooltipScroll = TooltipBeginFrame(window, domain, tooltipsEnabled, NULL);
    wchar_t summary[SUMMARY_CAPACITY] = {};
    const char* summaryKey = source.lanes[0].tooltipKey;
    const bool warning = family == PANEL_FAMILY_POWER ? PowerSummary(found, summary)
        : family == PANEL_FAMILY_SERVICES ? ServiceSummary(&found->history, summary)
        : family == PANEL_FAMILY_FARMS ? FarmSummary(&found->history, summary)
        : family == PANEL_FAMILY_DISTRIBUTION ? OfficeSummary(&found->history, false, summary, &summaryKey)
        : family == PANEL_FAMILY_RAIL_OFFICE ? OfficeSummary(&found->history, true, summary, &summaryKey)
        : family == PANEL_FAMILY_TRASH_STANDS ? StandSummary(&found->history, summary, &summaryKey)
        : family == PANEL_FAMILY_TECHNICAL ? TechnicalSummary(&found->history, summary, &summaryKey)
                                           : ConstructionSummary(&found->history, summary);
    wchar_t loads[160] = {};
    const char* loadsKey = NULL;
    const bool office = family == PANEL_FAMILY_DISTRIBUTION || family == PANEL_FAMILY_RAIL_OFFICE;
    if (office || family == PANEL_FAMILY_CONSTRUCTION)
    {
        const LaneDay* latest = LatestDay(&found->history, office ? OFFICE_OUT : CONSTRUCTION_OUT);
        loadsKey = family == PANEL_FAMILY_DISTRIBUTION ? TT_OFFICE_FULL : office ? TT_RAIL_FULL : TT_CONSTRUCTION_FULL;
        if (latest) LoadsLine(latest, source.fullMetric, source.partMetric,
                              family == PANEL_FAMILY_DISTRIBUTION ? STATS_TEXT_OFFICE_LOADS
                                  : office ? STATS_TEXT_RAIL_LOADS : STATS_TEXT_CONSTRUCTION_LOADS, loads);
    }
    static wchar_t jobs[320], jobsList[sizeof(g_ttList) / sizeof(g_ttList[0])];
    jobs[0] = jobsList[0] = 0;
    float button = 0.0f;
    if (office)
    {
        button = JobButtonWidth(AxisFontOr(view.font), dpi);
        JobLines(building, AxisFontOr(view.font), WindowTextRoom(window, view.baseX + dpi * 30.0f, dpi) -
                     (button > 0.0f ? button + dpi * JOB_BUTTON_GAP : 0.0f), dpi,
                 jobs, sizeof(jobs) / sizeof(jobs[0]), jobsList, sizeof(jobsList) / sizeof(jobsList[0]));
    }
    UtilityPanel panel = {};
    panel.tooltipDomain = domain;
    panel.interactionDomain = 11 + family;
    panel.loadState = found->loadState;
    panel.logicalId = found->logicalId;
    panel.generation = found->generation;
    panel.title = title;
    panel.summary = summary;
    panel.summaryColour = warning ? PANEL_LABEL_COLOUR : PANEL_DATA_COLOUR;
    panel.summaryKey = summaryKey;
    panel.more = loads;
    panel.moreKey = loadsKey;
    panel.jobs = jobs;
    panel.jobsList = jobsList;
    panel.jobsButton = button;
    panel.building = building;
    if (family == PANEL_FAMILY_POWER && LaneHasMetric(&found->history, POWER_FUEL)) panel.summaryKey = TT_HEAT_RUNWAY;
    panel.lanes = source.lanes;
    panel.laneCount = source.laneCount;
    panel.fill = FillLaneFrame;
    panel.history = &source;
    panel.dayCount = found->history.dayCount;
    const LaneSpan* ring = &found->history.span;
    panel.ring = { ring->count, ring->firstOrdinal, ring->lastOrdinal, ring->width };
    panel.maximumGrowth = maximumGrowth;
    const float newBottom = DrawUtilityPanel(game, window, &panel, view.font, view.baseX, view.bottom, dpi);
    GrowWindow(window, view.bottom, newBottom, maximumGrowth);
    StuckTooltip(family, building);
    if (office) EmptyTargetsTooltip(family, building);
    TooltipProbe(PanelFamilySpec(family)->tag, window, domain, found->logicalId, tooltipsEnabled);
    TooltipEndFrame(window, dpi, view.font, newBottom, tooltipScroll);
}

// A fault costs this family its panel until the next start, and nobody else anything. `building`
// is NULL for a power plant's window, which nobody has looked into yet.
static __declspec(noinline) void DrawFamilyGuarded(void* game, unsigned char* window, int family, unsigned char* building, int type)
{
    if (InterlockedCompareExchange(&g_familyRenderEnabled[family], 0, 0) <= 0 ||
        !StatsRenderClaimRenderThread()) return;
    __try
    {
        if (!building) building = WindowBuilding(window, PF_POWER_PLANT, PF_POWER_PLANT, &type);
        if (building) DrawFamilyPanel(game, window, family, building, type);
    }
    __except (g_host->faultFilter("stats building panel", GetExceptionInformation()))
    {
        InterlockedExchange(&g_familyRenderEnabled[family], -1);
        LaneRecordRenderFault(PanelFamilyLane(family));
        g_host->log("stats PANELS %s rendering disabled after a fault", PanelFamilySpec(family)->tag);
    }
}

static void DrawPowerHistory(void* game, unsigned char* window)
{
    if (PanelFamilyLane(PANEL_FAMILY_POWER)) DrawFamilyGuarded(game, window, PANEL_FAMILY_POWER, NULL, 0);
}

// --- The panels nobody else draws --------------------------------------------------
// One hook on the call that ends the draw of every open window (P_WINDOW_ENDDRAW). By then the
// game's builder is done, has written the window's bottom, and its draw batch and clipping are
// still open, which is where the builder hooks of the other panels draw too.
typedef void (*t_EndDraw)(void*);
static volatile LONG g_universalHook; // 1 in place, -1 refused or stood down after a fault

// The building whose own page this window shows, if a builder for its type ran. These are the
// renderer's own tests, in its order.
static __declspec(noinline) unsigned char* ProbePanelBuilding(unsigned char* window, int* type)
{
    if (!StatsSampleRange(window, W_FRAME_MAX + sizeof(float)) || *(window + W_CLOSING) || *(window + W_HIDDEN) ||
        *(int*)(window + W_WINDOW_KIND) != 0 || *(int*)(window + W_SUBJECT_KIND) != 0 ||
        *(int*)(window + W_PAGE) != 0) return NULL;
    unsigned char* building = *(unsigned char**)(window + W_BUILDING);
    if (!StatsSampleRange(building, PF_B_INACTIVE + 1) || !(*(float*)(building + B_COMPLETION) >= 1.0f) ||
        *(void**)(building + PF_B_REBUILD_JOB) || *(building + PF_B_INACTIVE) ||
        *(building + PF_B_DEMOLISHED)) return NULL;
    unsigned char* typeDesc = *(unsigned char**)(building + B_TYPEDESC);
    if (!StatsSampleRange(typeDesc, T_BUILDING_TYPE + sizeof(int))) return NULL;
    *type = *(int*)(typeDesc + T_BUILDING_TYPE);
    return building;
}

static __declspec(noinline) unsigned char* PanelBuilding(unsigned char* window, int* family, int* type)
{
    unsigned char* building;
    __try { building = ProbePanelBuilding(window, type); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
    if (!building) return NULL;
    *family = PanelFamilyOfType(*type);
    // Power plants have the factory builder, and the hook on that has drawn them.
    return *family >= 0 && *family != PANEL_FAMILY_POWER ? building : NULL;
}

static __declspec(noinline) void DrawUniversalPanel(void* game, void* window)
{
    void* drawn = g_builderDrewWindow;
    g_builderDrewWindow = NULL;
    // A naturally aligned LONG read is atomic on x64. This gate tests only
    // the flag; install and stand-down still publish with InterlockedExchange.
    if (!window || !game || drawn == window || g_universalHook <= 0) return;
    int family = -1, type = 0;
    unsigned char* building = NULL;
    __try
    {
        building = PanelBuilding((unsigned char*)window, &family, &type);
    }
    __except (g_host->faultFilter("stats universal panel gate", GetExceptionInformation()))
    {
        g_host->log("stats PANELS universal hook stood down after a fault");
        InterlockedExchange(&g_universalHook, -1);
        return;
    }
    if (building && PanelFamilyLane(family))
    {
        DrawFamilyGuarded(game, (unsigned char*)window, family, building, type);
    }
}

// Reached through the thunk below with the arguments of EndDraw, then RBX and RDI. EndDraw
// itself is called whatever happened before it, through the slot the game would have used.
static void UniversalPanelHook(void* panel2d, void* window, void* game)
{
    DrawUniversalPanel(game, window);
    (*(t_EndDraw*)(g_exeBase + P_PANEL2D_ENDDRAW_IAT))(panel2d);
}

int StatsRenderUniversalHookState(void) { return (int)InterlockedCompareExchange(&g_universalHook, 0, 0); }

static bool InstallUniversalPanelHook(void)
{
    static const unsigned char kWindowEndDraw[] = {
        0x48, 0x8B, 0xD3, 0x48, 0x8B, 0xCF, 0xE8, 0x93, 0xC3, 0x12, 0x00, // f(rcx = rdi, rdx = rbx)
        0x48, 0x8D, 0x0D, 0xDC, 0x6C, 0x2E, 0x00,                         // rcx = the panel
        0xFF, 0x15, 0xFE, 0x05, 0x19, 0x00,                               // EndDraw
        0x48, 0x8D, 0x15, 0x7B, 0x3D, 0x21, 0x00, 0x48, 0x8D, 0x0D, 0x18, 0xFC, 0x2B, 0x00,
        0xFF, 0x15, 0x62, 0x05, 0x19, 0x00,                               // PrintAllTexts("Basic")
        0x45, 0x33, 0xC0, 0x33, 0xD2, 0x48, 0x8D, 0x0D, 0xB6, 0x6C, 0x2E, 0x00,
        0xFF, 0x15, 0xF8, 0x05, 0x19, 0x00,                               // BeginDraw(NULL, false)
    };
    unsigned char* site = g_exeBase + P_WINDOW_ENDDRAW;
    void* endDraw = NULL;
    if (!Readable(g_exeBase + P_WINDOW_ENDDRAW_CHECK, sizeof(kWindowEndDraw)) ||
        memcmp(g_exeBase + P_WINDOW_ENDDRAW_CHECK, kWindowEndDraw, sizeof(kWindowEndDraw)) != 0 ||
        site + 6 + *(int*)(site + 2) != g_exeBase + P_PANEL2D_ENDDRAW_IAT ||
        !ResolveImport(P_PANEL2D_ENDDRAW_IAT, &endDraw)) return false;

    // The call stays an indirect call; only the slot it goes through changes. That is one
    // write of four bytes that lie in one cache line, so no thread can meet half of it.
    static_assert(((P_WINDOW_ENDDRAW + 2) & 63) <= 60, "the displacement crosses a cache line");
    unsigned char* thunk = g_host->allocNear(site, 32);
    if (!thunk) return false;
    static const unsigned char kCode[] = {
        0x48, 0x8B, 0xD3,                           // mov rdx,rbx   the window
        0x4C, 0x8B, 0xC7,                           // mov r8,rdi    the game
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,         // mov rax,UniversalPanelHook
        0xFF, 0xE0,                                 // jmp rax       and return to the game
    };
    void* code = thunk + sizeof(void*);
    void* hook = (void*)UniversalPanelHook;
    memcpy(thunk, &code, sizeof(code));
    memcpy(code, kCode, sizeof(kCode));
    memcpy((unsigned char*)code + 8, &hook, sizeof(hook));
    FlushInstructionCache(GetCurrentProcess(), thunk, 32);
    const long long displacement = thunk - (site + 6);
    if (displacement < -0x7FFFFFFFLL || displacement > 0x7FFFFFFFLL) return false;
    DWORD protection = 0, ignored = 0;
    if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &protection)) return false;
    InterlockedExchange(&g_universalHook, 1);
    InterlockedExchange((volatile LONG*)(site + 2), (LONG)displacement);
    FlushInstructionCache(GetCurrentProcess(), site, 6);
    VirtualProtect(site, 6, protection, &ignored);
    return true;
}

static __declspec(noinline) void DrawFactorySparkline(void* game, unsigned char* window)
{
    int type;
    unsigned char* building = WindowBuilding(window, FACTORY_TYPE, FACTORY_TYPE, &type);
    if (!building || !StatsSampleRange(g_exeBase + P_PANEL_FONT, sizeof(void*))) return;

    void* font = *(void**)(g_exeBase + P_PANEL_FONT);
    if (!font) return;
    void* axisFont = AxisFontOr(font);

    float dpi = LayoutFloat(P_DPI);
    float baseX = *(float*)(window + W_X) + *(float*)(window + W_OFFX);
    float baseY = *(float*)(window + W_Y) + *(float*)(window + W_OFFY);
    float chartY = baseY + dpi * 55.0f;
    float plotY = chartY + dpi * 30.0f;
    float plotHeight = dpi * 44.0f;
    // Right-anchor the compact trace the way the game does (baseX + W_WIDTH minus a
    // margin, its own idiom at 0x6F63F6; the frame itself ends DPI*27.5 before
    // baseX + W_WIDTH in mode 2, see WindowFrameX), which clears scrollbar and border,
    // falling back to the prior fixed boundary if the width reads implausibly. Deriving plotX from usableRight pins the trace to the right edge so
    // it clears the variable-length red error text ("No workers!", etc.) on the left.
    // The plausibility band below is a genuine sanity check now that W_WIDTH is a real
    // width: every legal width is DPI*{665..1024}, so it passes, and a window
    // whose frame pass has not yet populated +0x620 reads 0 and takes the fallback.
    // (While W_WIDTH was the +0x24 timer this same band silently acted as a TIME gate,
    // which is why a freshly opened panel looked right and then drifted out.)
    //
    // RIGHT MARGIN = DPI*130, the game's OWN constant for this exact idiom, not a
    // guess. At 0x6F63F6..0x6F6414 the game computes
    //     (window+0x28) + (window+0x04) + (window+0x620) - DPI * [0x90ABFC]
    // and [0x90ABFC] reads 130.0f in the pinned exe (the nearby variant at
    // 0x71A8D7 uses [.. ] = 100.0f). The previous DPI*64 was our own number and was
    // narrower than the strip the vertical scrollbar occupies, so the trace sat on
    // top of it. For scale: the scrollbar quad the frame pass hands to 0x6ED900 is
    // DPI*20 wide (0x6ED97C writes DPI*[0x90A940]=DPI*20 into the C3D_PANEL2D width
    // global 0xA082F8), positioned from an inset of DPI*5 (DPI*32 in mode +0x24C==2)
    // - so DPI*130 clears the bar and its inset with a comfortable gutter, and it is
    // the margin the game itself already keeps clear on this window.
    //
    // A factory's window is DPI*665 wide, giving usableRight = baseX + DPI*535 and
    // plotX = baseX + DPI*405 with the trace width unchanged at DPI*130. That is
    // still far right of X_INDENT (DPI*110), so the plot keeps its full width and
    // never collides with the label column at any legal window width.
    float windowWidth = StatsSampleRange(window + W_WIDTH, sizeof(float))
                        ? *(float*)(window + W_WIDTH) : 0.0f;
    float usableRight;
    if (_finite(windowWidth) && windowWidth > dpi * 200.0f && windowWidth < dpi * 3000.0f)
        usableRight = baseX + windowWidth - dpi * 130.0f;
    else
        // Fallback for a frame pass that has not populated +0x620 yet. DPI*552 is
        // left of the scrollbar, which starts at baseX + DPI*598 in the DPI*665 window.
        usableRight = baseX + dpi * 552.0f;
    float plotWidth = dpi * 130.0f;         // narrow trace
    float plotX = usableRight - plotWidth;  // right-anchored: trace ends at usableRight
    float chartX = plotX;                   // "Output" title band above the trace

    memset(&g_factoryScratch, 0, sizeof(g_factoryScratch));
    memset(g_compactDayScratch, 0, sizeof(g_compactDayScratch));
    // CopyFullHistory overwrites [0, fullCount); no caller reads beyond it.
    // Do not clear 96 frames of metrics for every redraw.
    StatsRenderFactoryRef* factory = &g_factoryScratch;
    RenderDay* days = g_compactDayScratch;
    StatsRenderDailyFrame* fullFrames = g_fullFrameScratch;
    bool found = FindFactory(building, factory);
    int count = 0;
    long long durableStart = -1;
    long long durableEnd = -1;
    int fullCount = found ? CopyFullHistory(factory, fullFrames, STATS_RENDER_FULL_DAYS,
                                             &durableStart, &durableEnd) : 0;
    if (fullCount >= 2)
    {
        int first = fullCount > RENDER_HISTORY_DAYS ? fullCount - RENDER_HISTORY_DAYS : 0;
        count = 0;
        for (int frameIndex = first; frameIndex < fullCount; frameIndex++)
        {
            const StatsRenderDailyFrame* frame = &fullFrames[frameIndex];
            RenderDay* target = &days[count];
            target->year = frame->year;
            target->day = frame->day;
            target->present = 0;
            target->epochHash = frame->epochHash;
            bool present = false;
            for (int metric = 0; metric < frame->outputCount; metric++)
            {
                int slot = frame->outputs[metric].descriptorSlot;
                if (slot >= 0 && slot < factory->outputCount &&
                    factory->outputs[slot].resourceKey == factory->primaryOutputKey)
                {
                    target->quantity = frame->outputs[metric].quantity;
                    target->observedDays = frame->observedDays ? frame->outputs[metric].observedDays : 1;
                    target->present = 1;
                    present = true;
                    break;
                }
            }
            if (present) count++;
        }
    }
    double maximum = 0.0;
    for (int i = 0; i < count; i++)
        if (days[i].quantity > maximum) maximum = days[i].quantity;

    if (InterlockedCompareExchange(&g_anchorLogged, 1, 0) == 0)
    {
        g_host->log("stats M3 anchor window_x=%.1f off_x=%.1f window_y=%.1f off_y=%.1f dpi=%.3f chart=(%.1f,%.1f %.1fx%.1f) factory=%d resource=%d days=%d full_days=%d",
                    *(float*)(window + W_X), *(float*)(window + W_OFFX),
                    *(float*)(window + W_Y), *(float*)(window + W_OFFY), dpi,
                    chartX, chartY, plotWidth, plotHeight, found ? factory->logicalId : -1,
                    found ? factory->primaryOutputResource : -1, count, fullCount);
    }

    // Per-frame hover state for this panel (shared tooltip engine), read once
    // before any hit-test below. Same content-space transform as the other panels.
    const float scrollPixels = TooltipBeginFrame(window, TT_DOMAIN_FACTORY,
        g_statsRuntimeFeatures.factoryTooltips != 0, NULL);
    if (fullCount > 0)
        TooltipSetRange(g_fullFramePlanScratch.bucketWidth, g_fullFramePlanScratch.startOrdinal,
                        g_fullFramePlanScratch.endOrdinal);

    PanelLabel(font, chartX, chartY, plotWidth, dpi * 25, dpi, PANEL_LABEL_COLOUR, L"Output");
    // Hover: the compact sparkline's title plus its trace rect.
    TooltipHitTest(TT_DOMAIN_FACTORY, TT_FACTORY_OUTPUT, NULL,
                   chartX, chartY - dpi * 4.0f, plotX + plotWidth, plotY + plotHeight);
    if (count < 2)
        g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, chartX,
                           chartY + dpi * 38.0f, PANEL_DATA_COLOUR,
                           L"%ls", L"Collecting...");
    else
    {
        const C3DColor outputColor = { 0.32f, 0.025f, 0.015f, 1.0f };
        if (!DrawGraphSegments(days, count, plotX, plotY,
                               plotWidth, plotHeight, dpi, 0.0, maximum,
                               &outputColor, 3.25f, false, 0.0f))
            g_printLeftUnicode(g_exeBase + P_FONTMANAGER, font, chartX,
                               chartY + dpi * 38.0f, PANEL_DATA_COLOUR,
                               L"%ls", L"History unavailable");
        else
            TooltipHitPoint(days, count, plotX, plotY, plotWidth, plotHeight, dpi,
                            DailyFlowUnit(factory->primaryOutputUnit), SPARK_PRECISION);
    }
    if (found && g_statsRuntimeFeatures.fullChart)
        DrawFullChartInteractionProbe(game, window, factory, days, count, maximum,
                                       fullFrames, fullCount, durableStart, durableEnd,
                                       axisFont, baseX, dpi);

    // Probe, then the hovered element's tooltip LAST so it sits above everything
    // this panel drew.
    //
    // WE PASS NO CONTENT BOTTOM (0 = unknown). This used to read window+0x250 and
    // clamp the box to it, which is the bug that made the factory tooltip's
    // background vanish after a frame: +0x250 is a PER-FRAME RUNNING CURSOR that
    // FUN_1406EFF50 resets to 0 every pass (0x6F26A0/0x6F26A7 - G1/G2 in
    // STATION_WINDOW_GEOMETRY_RE.md), and the factory builder's only write to it is
    // its footer at 0x79DD87. Whenever that value came back reset or short, the
    // clamp collapsed and the background quad was either squashed to a sliver or
    // pushed above the scissor top, where the pixel shader discarded it while the
    // text - queued into C3D_FONTMANAGER, which the scissor never touches - still
    // drew. TooltipEndFrame now clamps to the real visible band (+0x61C).
    TooltipProbe("factory", window, TT_DOMAIN_FACTORY, found ? factory->logicalId : -1,
                 g_statsRuntimeFeatures.factoryTooltips != 0);
    TooltipEndFrame(window, dpi, font, 0.0f, scrollPixels);
}

static void DrawFactoryPanel(void* game, void* window)
{
#if STATS_FEAT_HEAT_PROBE
    // Diagnostic only. This proves type 70 reaches the existing 0x7D74D0 hook;
    // HeatProbeObservePanel installs no hook and never draws or writes the window.
    if (g_statsRuntimeFeatures.heatProbe) HeatProbeObservePanel(window);
#endif
#if STATS_FEAT_WATER
    __try
    {
        WaterPanelProbeObserve(window);
    }
    __except (g_host->faultFilter("stats water panel observation", GetExceptionInformation()))
    {
        WaterPanelProbeRecordFault();
    }
#endif
    // The factory builder 0x7D74D0 also serves the utility/heat/water families, so
    // it is the widest routing observer we own - if a warehouse were ever routed
    // here it would show up as type=5 on a PANEL_SUBJECT line.
    StatsRenderNoteWindowSubject("factory", window);
    if (!window) return;
    if (!StatsRenderClaimRenderThread()) return;

#if STATS_FEAT_HEAT_HISTORY
    if (InterlockedCompareExchange(&g_heatRenderEnabled, 0, 0) > 0)
    {
        __try
        {
            DrawHeatHistory(game, (unsigned char*)window);
        }
        __except (g_host->faultFilter("stats heating panel", GetExceptionInformation()))
        {
            g_host->log("stats HEAT panel rendering disabled after a fault");
            InterlockedExchange(&g_heatRenderEnabled, -1);
            HeatHistoryRecordRenderFault();
        }
    }
#endif
#if STATS_FEAT_WATER
    if (InterlockedCompareExchange(&g_waterRenderEnabled, 0, 0) > 0)
    {
        __try
        {
            DrawWaterHistory(game, (unsigned char*)window);
        }
        __except (g_host->faultFilter("stats treatment panel", GetExceptionInformation()))
        {
            g_host->log("stats WATER panel rendering disabled after a fault");
            InterlockedExchange(&g_waterRenderEnabled, -1);
            WaterHistoryRecordRenderFault();
        }
    }
#endif
    DrawPowerHistory(game, (unsigned char*)window);
    if (!InterlockedCompareExchange(&g_renderEnabled, 0, 0)) return;
    __try
    {
        DrawFactorySparkline(game, (unsigned char*)window);
    }
    __except (g_host->faultFilter("stats factory panel", GetExceptionInformation()))
    {
        g_host->log("stats M3 factory-panel rendering disabled after a fault");
        InterlockedExchange(&g_renderEnabled, 0);
    }
}

static void FactoryPanelHook(void* game, void* window, void* p3)
{
    g_originalFactoryPanel(game, window, p3);
    DrawFactoryPanel(game, window);
}

// --- The widest panel observer ------------------------------------------------
// exe+0x72EDE0 is the shared per-window base: the open-window renderer
// FUN_1406EA0E3 calls it (game, window) from 69 sites, one per window kind, BEFORE
// the per-type builder runs. Post-hooking it therefore sees every panel the redraw
// loop opens, including kinds no builder of ours is hooked to. It is a pure
// observer: calls the original first, then does nothing but the one-shot subject
// trace, and once that trace is full it costs a single atomic load per call. It
// never draws, never writes to the window, and cannot disable a render lane.
// ABI pinned at the call site: 0x6EA6AB `mov rdx,rsi` / 0x6EA6AE `mov rcx,rdi`
// / 0x6EA6B1 `call 0x72EDE0` - RCX = game, RDX = window, no third argument.
typedef void (*t_WindowBase)(void*, void*);
static t_WindowBase g_originalWindowBase;

static void WindowBaseObserverHook(void* game, void* window)
{
    g_originalWindowBase(game, window);
    StatsRenderNoteWindowSubject("window", window);
}

// --- What the dashboard draws with --------------------------------------------------
// The small font is used for every cell, often several times to fit one
// label. Validate it once per drawing batch and forget it on restore.
static void* g_drawSmallFont;
bool StatsDrawBegin(StatsDrawSurface* surface)
{
    if (!surface || !g_drawGraphSegment || !g_printLeftUnicode || !g_panelEndDraw || !g_printAllTexts ||
        !g_panelBeginDraw || !g_panelSetClipping || InterlockedCompareExchange(&g_tooltipTopLayer, 0, 0) <= 0 || !GraphGlobalsReady() ||
        !StatsSampleRange(g_exeBase + P_PANEL_FONT, sizeof(void*)) || !*(void**)(g_exeBase + P_PANEL_FONT) ||
        !StatsSampleRange(g_exeBase + P_SCREEN_HEIGHT, 2 * sizeof(int))) return false;
    g_drawSmallFont = AxisFontOr(*(void**)(g_exeBase + P_PANEL_FONT));
    surface->dpi = LayoutFloat(P_DPI);
    surface->width = (float)*(int*)(g_exeBase + P_SCREEN_WIDTH);
    surface->height = (float)*(int*)(g_exeBase + P_SCREEN_HEIGHT);
    return surface->dpi > 0.0f && surface->width >= 320.0f && surface->width < 16384.0f &&
           surface->height >= 240.0f && surface->height < 16384.0f;
}

static bool g_drawBatchOpen = true;
bool StatsDrawBatchIsOpen(void) { return g_drawBatchOpen; }

void StatsDrawBarrier(void)
{
    // Said before the first call and after the last: a fault in any of them leaves a batch nobody may end.
    g_drawBatchOpen = false;
    g_panelEndDraw(g_exeBase + P_PANEL2D);
    g_printAllTexts(g_exeBase + P_FONTMANAGER, g_basicTechnique);
    g_panelBeginDraw(g_exeBase + P_PANEL2D, NULL, false);
    g_drawBatchOpen = true;
    // The whole screen, as the game has it after every window (0x7213C0).
    g_panelSetClipping(g_exeBase + P_PANEL2D, 0.0f, (float)*(int*)(g_exeBase + P_SCREEN_HEIGHT), 0.0f, 0.0f);
}

// Size, position, rotation and colour of what is drawn next. Whoever draws after us may count on them.
#define P2D_STATE 0x288
static_assert(sizeof(StatsDrawState) == 0x2BC - P2D_STATE, "the panel's state has moved");
__declspec(noinline) void StatsDrawKeep(StatsDrawState* state)
{
    memcpy(state, g_exeBase + P_PANEL2D + P2D_STATE, sizeof(*state));
    g_drawBatchOpen = true;
}
__declspec(noinline) void StatsDrawRestore(const StatsDrawState* state)
{
    g_drawSmallFont = NULL;
    memcpy(g_exeBase + P_PANEL2D + P2D_STATE, state, sizeof(*state));
}

// One segment without endpoints is one quad of the game's white texture (0x32836A), as long as the
// segment and as high as it is thick. The outermost of that texture's 32 texels is 93% opaque, which
// shows on a large quad. Two of them leave half a percent.
void StatsDrawFill(float x, float y, float width, float height, const float* rgba)
{
    if (!(width > 0.0f) || !(height > 0.0f)) return;
    GraphSegmentCommand command = {};
    command.x0 = x;
    command.x1 = x + width;
    command.y0 = command.y1 = y + height * 0.5f;
    command.color = { rgba[0], rgba[1], rgba[2], rgba[3] };
    command.thickness = height;
    g_drawGraphSegment(NULL, &command);
    if (rgba[3] >= 1.0f) g_drawGraphSegment(NULL, &command);
}

static void* DrawFont(bool small)
{
    if (small && g_drawSmallFont) return g_drawSmallFont;
    void* font = *(void**)(g_exeBase + P_PANEL_FONT);
    return small ? AxisFontOr(font) : font;
}

void StatsDrawLabel(bool small, float x, float y, unsigned long colour, const wchar_t* text)
{
    PrintText(DrawFont(small), x, y, colour, text);
}

void StatsDrawDate(long long ordinal, wchar_t* out, size_t capacity) { FormatOrdinalDate(ordinal, out, capacity); }

float StatsDrawLineHeight(bool small)
{
    float width, height;
    void* font = DrawFont(small);
    if (TooltipMeasureArmed(font) && MeasureLineW(font, L"Ag", &width, &height) && height > 0) return height;
    return floorf((small ? 17.0f : 22.0f) * LayoutFloat(P_DPI) + 0.5f);
}

void StatsDrawLine(float x, float y, float endX, float endY, float thickness, const float* rgba)
{
    GraphSegmentCommand line = {};
    line.x0 = x; line.y0 = y; line.x1 = endX; line.y1 = endY;
    line.thickness = thickness;
    line.color = { rgba[0], rgba[1], rgba[2], rgba[3] };
    g_drawGraphSegment(NULL, &line);
}

float StatsDrawTextWidth(bool small, const wchar_t* text)
{
    float width = 0.0f, height = 0.0f;
    void* font = DrawFont(small);
    if (TooltipMeasureArmed(font) && MeasureLineW(font, text, &width, &height)) return width;
    const float size = floorf((small ? 17.0f : 22.0f) * LayoutFloat(P_DPI) + 0.5f);
    return GlyphWidth(text, size);
}

void StatsFriendlyName(const char* source, wchar_t* out, size_t capacity) { FriendlyResourceName(source, out, capacity); }
bool StatsCursor(float* x, float* y) { return ReadCursorPos(x, y); }

int StatsRenderCopyFactoryAt(int index, StatsRenderFactoryRef* out)
{
    if (index < 0 || index >= STATS_RENDER_FACTORY_CAPACITY || !out) return 0;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        const LONG current = InterlockedCompareExchange(&g_publishedFactorySnapshot, 0, 0);
        if (current < 0 || current > 1) return 0;
        const RenderFactorySnapshot* slot = &g_factorySnapshots[current];
        const LONG before = InterlockedCompareExchange((volatile LONG*)&slot->sequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const bool found = index < slot->count && slot->factories[index].building;
        if (found) *out = slot->factories[index];
        MemoryBarrier();
        if (before == InterlockedCompareExchange((volatile LONG*)&slot->sequence, 0, 0)) return found ? 1 : 0;
    }
    return -1;
}

#include "stats_town.h"

int FactoryCopyWaterConsumers(FactoryWaterRow* out, int maxOut)
{
    if (!out || maxOut <= 0) return 0;
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        const LONG64 load = InterlockedCompareExchange64(&g_historyLoadState, 0, 0);
        const LONG index = InterlockedCompareExchange(&g_publishedFactorySnapshot, 0, 0);
        if (!load || index < 0 || index > 1) return 0;
        RenderFactorySnapshot* slot = &g_factorySnapshots[index];
        const LONG sequence = InterlockedCompareExchange(&slot->sequence, 0, 0);
        if (sequence & 1) { YieldProcessor(); continue; }
        const int count = slot->count;
        int n = 0;
        for (int i = 0; i < count && i < STATS_RENDER_FACTORY_CAPACITY && n < maxOut; ++i)
        {
            const FactoryWaterRow& row = slot->factories[i].liveWater;
            if (row.building && row.loadState == load) out[n++] = row;
        }
        MemoryBarrier();
        if (sequence == InterlockedCompareExchange(&slot->sequence, 0, 0) &&
            load == InterlockedCompareExchange64(&g_historyLoadState, 0, 0)) return n;
    }
    return 0;
}

void StatsRenderSetTravelUnits(float unitsPerHour, float despawnHours)
{
    if (_finite(unitsPerHour) && unitsPerHour > 0.0f) g_p70UnitsPerHour = unitsPerHour;
    if (_finite(despawnHours) && despawnHours > 0.0f) g_despawnHours = despawnHours;
}

void StatsRenderInit(const TsmHost* host, unsigned char* exeBase,
                     void* printLeftUnicode, void* getString)
{
    g_host = host;
    g_exeBase = exeBase;
    g_printLeftUnicode = (t_PrintLeftUnicode)printLeftUnicode;
    char ladder[32] = {};
    char shape[16] = {};
    host->configString("plugins\\stats.ini", "diagnostics", "graph_segment_ladder",
                       ladder, sizeof(ladder), "0");
    host->configString("plugins\\stats.ini", "diagnostics", "graph_segment_ladder_shape",
                       shape, sizeof(shape), "real");
    char* end = NULL;
    long requested = strtol(ladder, &end, 10);
    g_graphLadderSegments = end != ladder && *end == 0 && requested > 0 && requested <= 4096
        ? (int)requested : 0;
    g_graphLadderShape = _stricmp(shape, "flat") == 0 ? 1
        : (_stricmp(shape, "zigzag") == 0 ? 2 : 0);
    InterlockedExchange(&g_graphLadderLogCount, 0);
    if (g_graphLadderSegments > 0)
        host->log("stats GRAPH_LADDER armed segments=%d shape=%d log_cap=%d",
                  g_graphLadderSegments, g_graphLadderShape, GRAPH_LADDER_LOG_CAP);
    StatsLocalizationInit(host, exeBase, (StatsGetString)getString);
    InterlockedExchange(&g_renderEnabled, 1);
    InterlockedExchange(&g_storageCullProven, 0);
    InterlockedExchange(&g_graphEnabled, 0);
    InterlockedExchange(&g_graphUnavailableLogged, 0);
    InterlockedExchange(&g_interactionEnabled, 0);
    InterlockedExchange(&g_renderThreadId, 0);
    InterlockedExchange(&g_renderThreadRejectLogged, 0);
    InterlockedExchange(&g_interactionLogged, 0);
    g_interactionRecency = 0;
    memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
}

bool StatsRenderInstall(void)
{
    if (!g_host || !g_exeBase || !g_printLeftUnicode)
    {
        if (g_host) g_host->log("stats M3 no PrintLeftUnicode import - factory panel left unchanged");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }
    if (!RenderThreadClaimSelfTest())
    {
        g_host->log("stats render-thread ownership self-test failed");
        return false;
    }
    if (!HistoryResponseMatchSelfTest())
    {
        g_host->log("stats factory-history response identity self-test failed");
        return false;
    }
    if (!DateRangeFilterSelfTest())
    {
        g_host->log("stats M3 date-range filter self-test failed - factory panel left unchanged");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }
    g_host->log("stats M3 date-range filter self-test passed presets=7 inclusive=1 "
                "default=trailing_year");
    // Warehouse empty-lane culling. Deliberately NOT fatal, unlike the three
    // above. Those decide what a drawn number MEANS - which thread owns the
    // draw, which response a chart belongs to, which days a point describes - so
    // getting one wrong puts a wrong number on screen and standing the panel
    // down is the honest answer. Culling only decides which lanes are worth the
    // reader's screen; if its arithmetic is unproven the honest answer is the
    // behaviour it replaced, so the latch stays off and every lane is drawn.
    InterlockedExchange(&g_storageCullProven, StorageCullSelfTest() ? 1 : 0);
    g_host->log(InterlockedCompareExchange(&g_storageCullProven, 0, 0)
        ? "stats STORAGE cull self-test PASS (absent != measured zero, re-decided "
          "per displayed range, never hides every lane) ini=%d"
        : "stats STORAGE cull self-test FAIL - empty-lane culling disabled, every "
          "resource lane drawn as before ini=%d",
        g_statsRuntimeFeatures.storageCullEmpty);
    // Layout contract proof. A failure does not disable anything - Reserve() still
    // enforces every invariant at draw time - but it must be loud in the log.
    g_host->log(StationLayoutSelfTest()
        ? "stats STATION layout self-test PASS (no overlap, no empty section, "
          "no notice without space, notice row always reserved)"
        : "stats STATION layout self-test FAIL - station block may truncate more "
          "than expected (draw-time Reserve still prevents overlap)");

    static const unsigned char kGraphSegmentPrologue[] = {
        0x40, 0x53, 0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00,
        0x00, 0xF2, 0x0F, 0x10, 0x42, 0x18, 0x48, 0x8B,
        0xDA, 0xF2, 0x0F, 0x5C, 0x42, 0x08, 0xF2, 0x0F,
        0x10, 0x4A, 0x20, 0xF2, 0x0F, 0x5C, 0x4A, 0x10,
    };
    unsigned char* graphSegment = g_exeBase + P_GRAPH_SEGMENT;
    if (!Readable(graphSegment, sizeof(kGraphSegmentPrologue)) ||
        memcmp(graphSegment, kGraphSegmentPrologue, sizeof(kGraphSegmentPrologue)) != 0)
    {
        g_host->log("stats M3 graph segment signature mismatch - factory panel left unchanged");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }

    if (!Readable(g_exeBase + P_PANEL2D, 0x2BC))
    {
        g_host->log("stats M3 panel object unavailable - factory panel left unchanged");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }
    void** panelDrawSlot = (void**)(g_exeBase + P_PANEL_DRAW_IAT);
    if (!Readable(panelDrawSlot, sizeof(*panelDrawSlot)) || !*panelDrawSlot ||
        !Readable(*panelDrawSlot, 1))
    {
        g_host->log("stats M3 panel Draw IAT unavailable - factory panel left unchanged");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }
    g_drawGraphSegment = (t_DrawGraphSegment)graphSegment;

    static const unsigned char kExpandControlPrologue[] = {
        0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24,
        0x10, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x0F, 0x28, 0xCA,
    };
    unsigned char* expandControl = g_exeBase + P_EXPAND_CONTROL;
    if (g_statsRuntimeFeatures.fullChart &&
        Readable(expandControl, sizeof(kExpandControlPrologue)) &&
        memcmp(expandControl, kExpandControlPrologue, sizeof(kExpandControlPrologue)) == 0)
    {
        g_drawExpandControl = (t_DrawExpandControl)expandControl;
        InterlockedExchange(&g_interactionEnabled, 1);
    }
    else if (g_statsRuntimeFeatures.fullChart)
        g_host->log("stats M3 native expand-control signature mismatch - chart interaction disabled");

    // Resolve the native cursor source for hover tooltips (GetMouseSolid import +
    // the C3D_INPUT object). Validate both before arming; self-disables on fault.
    // One arming path serves all three panels - station, warehouse and factory -
    // so it runs when ANY of the three tooltip flags is on.
    InterlockedExchange(&g_tooltipEnabled, 0);
    const bool anyTooltips = g_statsRuntimeFeatures.stationTooltips ||
                              g_statsRuntimeFeatures.storageTooltips ||
                              g_statsRuntimeFeatures.factoryTooltips ||
                              g_statsRuntimeFeatures.mineTooltips ||
                              g_statsRuntimeFeatures.heatTooltips ||
                              g_statsRuntimeFeatures.waterTooltips ||
                              g_statsRuntimeFeatures.powerTooltips ||
                              g_statsRuntimeFeatures.serviceTooltips ||
                              g_statsRuntimeFeatures.farmTooltips ||
                              g_statsRuntimeFeatures.distributionTooltips ||
                              g_statsRuntimeFeatures.trashTooltips ||
                              g_statsRuntimeFeatures.technicalTooltips ||
                              g_statsRuntimeFeatures.constructionTooltips ||
                              g_statsRuntimeFeatures.railTooltips ||
                              g_statsRuntimeFeatures.dashboard; // the same cursor, barrier and fonts
    if (anyTooltips)
    {
        void** mouseSlot = (void**)(g_exeBase + P_MOUSE_GETSOLID_IAT);
        unsigned char* mouseObj = g_exeBase + P_MOUSE_OBJECT;
        if (Readable(mouseSlot, sizeof(*mouseSlot)) && *mouseSlot && Readable(*mouseSlot, 1) &&
            Readable(mouseObj, sizeof(void*)))
        {
            g_getMouseSolid = (t_GetMouseSolid)(*mouseSlot);
            g_mouseObject = (void*)mouseObj;
            InterlockedExchange(&g_tooltipEnabled, 1);
            g_host->log("stats hover tooltips armed (cursor import + object resolved) "
                        "station=%d storage=%d factory=%d mine=%d heat=%d water=%d power=%d "
                        "services=%d farms=%d distribution=%d trash=%d technical=%d construction=%d rail_office=%d",
                        g_statsRuntimeFeatures.stationTooltips,
                        g_statsRuntimeFeatures.storageTooltips,
                        g_statsRuntimeFeatures.factoryTooltips,
                        g_statsRuntimeFeatures.mineTooltips,
                        g_statsRuntimeFeatures.heatTooltips,
                        g_statsRuntimeFeatures.waterTooltips,
                        g_statsRuntimeFeatures.powerTooltips,
                        g_statsRuntimeFeatures.serviceTooltips,
                        g_statsRuntimeFeatures.farmTooltips,
                        g_statsRuntimeFeatures.distributionTooltips,
                        g_statsRuntimeFeatures.trashTooltips,
                        g_statsRuntimeFeatures.technicalTooltips,
                        g_statsRuntimeFeatures.constructionTooltips,
                        g_statsRuntimeFeatures.railTooltips);
        }
        else
            g_host->log("stats hover tooltips unavailable - cursor import/object unresolved");

        // Gate 1: the compositing barrier. All four imports must resolve and the
        // technique global must still read "Basic"; anything missing leaves the
        // tooltip drawing exactly as it does today (under the panel text) instead
        // of half-executing a barrier.
        InterlockedExchange(&g_tooltipTopLayer, 0);
        void* endDraw = NULL;
        void* printAll = NULL;
        void* beginDraw = NULL;
        void* setClipping = NULL;
        const char* technique = (const char*)(g_exeBase + P_BASIC_TECHNIQUE);
        if (ResolveImport(P_PANEL2D_ENDDRAW_IAT, &endDraw) &&
            ResolveImport(P_FONTMGR_PRINTALL_IAT, &printAll) &&
            ResolveImport(P_PANEL2D_BEGINDRAW_IAT, &beginDraw) &&
            ResolveImport(P_PANEL2D_SETCLIP_IAT, &setClipping) &&
            Readable(g_exeBase + P_FONTMANAGER, sizeof(void*)) &&
            Readable(technique, 6) && memcmp(technique, "Basic", 6) == 0)
        {
            g_panelEndDraw = (t_PanelEndDraw)endDraw;
            g_printAllTexts = (t_PrintAllTexts)printAll;
            g_panelBeginDraw = (t_PanelBeginDraw)beginDraw;
            g_panelSetClipping = (t_PanelSetClipping)setClipping;
            g_basicTechnique = technique;
            InterlockedExchange(&g_tooltipTopLayer, 1);
            g_host->log("stats tooltip top-layer armed (barrier imports resolved)");
        }
        else
            g_host->log("stats tooltip top-layer unavailable - tooltip keeps the old layering");

        // Gate 2: exact sizing. Only the expected export address is resolved here;
        // the vtable comparison itself has to wait for the panel font to exist.
        InterlockedExchange(&g_tooltipMeasure, 0);
        g_calcRectExpected = NULL;
        HMODULE engine = GetModuleHandleA("C3DDLL64.dll");
        if (engine)
            g_calcRectExpected = (void*)GetProcAddress(engine,
                "?CalcRectLeftUnicodeNoArg@C3D_BITMAP_FONT@@UEAA?AUC3DRECT@@MMPEB_W@Z");
        if (!g_calcRectExpected)
            g_host->log("stats tooltip exact sizing unavailable - CalcRectLeftUnicodeNoArg "
                        "not exported; keeping the width estimate");

        // Gate 3: non-varargs tooltip text. Falls back to the existing L"%ls" call.
        void* printNoArg = NULL;
        g_printLeftNoArg = ResolveImport(P_PRINTLEFT_NOARG_IAT, &printNoArg)
            ? (t_PrintLeftUnicodeNoArg)printNoArg : NULL;
        if (!g_printLeftNoArg)
            g_host->log("stats tooltip PrintLeftUnicodeNoArg import unresolved - "
                        "keeping the formatted text call");
    }

    static const unsigned char kFactoryPanelPrologue[] = {
        0x48, 0x8B, 0xC4,
        0x55, 0x56, 0x57,
        0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
        0x48, 0x8D, 0xA8, 0xF8, 0xF3, 0xFF, 0xFF,
    };
    if (!g_host->installInlineHook(g_exeBase + P_FACTORY_PANEL_RVA,
                                   (void*)FactoryPanelHook,
                                   (void**)&g_originalFactoryPanel,
                                   kFactoryPanelPrologue,
                                   sizeof(kFactoryPanelPrologue),
                                   "factory panel"))
    {
        g_host->log("stats M3 factory-panel hook refused - collector remains active");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }

    g_host->log("stats M3 factory-panel sparkline installed at exe+0x%X", P_FACTORY_PANEL_RVA);

    // Fail-closed: any byte that is not as pinned, and every family but power keeps the game's own
    // panels. They go on being collected, and nothing else is touched.
    if (!g_statsRuntimeFeatures.universalPanelHook ||
        !(g_statsRuntimeFeatures.services || g_statsRuntimeFeatures.farms ||
          g_statsRuntimeFeatures.distributionOffice || g_statsRuntimeFeatures.trashStands ||
          g_statsRuntimeFeatures.technicalServices || g_statsRuntimeFeatures.constructionOffice ||
          g_statsRuntimeFeatures.railOffice))
        g_host->log("stats PANELS universal hook not wanted - call at exe+0x%X left alone", P_WINDOW_ENDDRAW);
    else if (InstallUniversalPanelHook())
        g_host->log("stats PANELS universal hook installed at exe+0x%X services=%d farms=%d "
                    "distribution=%d trash=%d technical=%d construction=%d rail_office=%d",
                    P_WINDOW_ENDDRAW, g_statsRuntimeFeatures.services, g_statsRuntimeFeatures.farms,
                    g_statsRuntimeFeatures.distributionOffice, g_statsRuntimeFeatures.trashStands,
                    g_statsRuntimeFeatures.technicalServices, g_statsRuntimeFeatures.constructionOffice,
                    g_statsRuntimeFeatures.railOffice);
    else
    {
        InterlockedExchange(&g_universalHook, -1);
        g_host->log("stats PANELS universal hook REFUSED at exe+0x%X - every family but power is "
                    "collected but not drawn", P_WINDOW_ENDDRAW);
    }

    // Diagnostic observer on the shared per-window base. Optional and fail-open:
    // if the signature does not match this build, or the flag is off, everything
    // else keeps working and we simply lose the PANEL_SUBJECT hook=window lines.
    if (g_statsRuntimeFeatures.panelSubjectProbe)
    {
        static const unsigned char kWindowBasePrologue[] = {
            0x48, 0x8B, 0xC4,
            0x55, 0x56, 0x57,
            0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x8D, 0xA8, 0x38, 0xF2, 0xFF, 0xFF,
        };
        if (g_host->installInlineHook(g_exeBase + P_WINDOW_BASE_RVA,
                                      (void*)WindowBaseObserverHook,
                                      (void**)&g_originalWindowBase,
                                      kWindowBasePrologue,
                                      sizeof(kWindowBasePrologue),
                                      "shared window base (panel-subject probe)"))
            g_host->log("stats PANEL_SUBJECT window observer installed at exe+0x%X",
                        P_WINDOW_BASE_RVA);
        else
            g_host->log("stats PANEL_SUBJECT window observer refused - builder-level "
                        "subject lines only");
    }
    return true;
}
