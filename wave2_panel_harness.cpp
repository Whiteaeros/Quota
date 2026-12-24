// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// wave2_panel_harness.cpp - the panels themselves, drawn outside the game.
//
// It includes the real stats_render.cpp and stands in for what the game provides: a window,
// the text queue, the line primitive, the expand control and the mouse. So it can say what a
// panel prints, that no two texts share a place, what a click changes and what the tooltip
// over a given point reads. Histories are made up; the heat and water collectors are replaced
// by the two functions the panels call.
//
// What it does NOT cover: the game's own rows above ours, and anything about pixels. How wide a
// text is comes from the game's font file when a copy of it is there; see LoadFont.
//
// usage: wave2_panel_harness DIRECTORY_WITH_plugins\stats_strings.ini [en|ru] [DUMP_FILE] [SCRATCH_DIRECTORY]

#include "heat_history.h"
#include "water_history.h"
#include "mine_render.h"
#include "station_render.h"
#include "storage_render.h"
#define HeatHistoryCopyBuildingForPointer FakeHeatCopy
#define WaterHistoryCopyBuildingForPointer FakeWaterCopy
bool FakeHeatCopy(void* building, HeatRenderBuilding* out);
bool FakeWaterCopy(void* building, WaterRenderBuilding* out);
#include "stats_render.cpp" // deliberate: reach the panels' static functions
#undef HeatHistoryCopyBuildingForPointer
#undef WaterHistoryCopyBuildingForPointer

#include <stdarg.h>

StatsRuntimeFeatures g_statsRuntimeFeatures;

namespace
{
#include "panel_harness_game.h"

// --- histories ------------------------------------------------------------------------------

HeatRenderBuilding g_heatHistory;
WaterRenderBuilding g_waterHistory;
bool g_haveWater = true;

void BuildUtilities(int kind)
{
    memset(&g_heatHistory, 0, sizeof(g_heatHistory));
    memset(&g_waterHistory, 0, sizeof(g_waterHistory));
    g_heatHistory.loadState = g_waterHistory.loadState = 1;
    g_heatHistory.logicalId = g_waterHistory.logicalId = 1;
    g_heatHistory.generation = g_waterHistory.generation = 1;
    g_waterHistory.treatmentKind = kind;
    // 200 days to 1983/200; the newest of them daily. Day 1983/190 was not recorded whole.
    long long last = 1983 * 365 + 200;
    for (int i = 199; i >= 0; --i)
    {
        long long ordinal = last - i;
        bool whole = ordinal != 1983 * 365 + 190;
        HeatRenderDay heat = {};
        heat.year = (int)(ordinal / 365); heat.day = (int)(ordinal % 365);
        heat.partial = !whole;
        heat.generatedValid = heat.fuelConsumedValid = heat.fuelStockValid = heat.staffingValid =
            heat.factorValid = whole;
        heat.generatedGJ = 150.0 + ordinal % 7; heat.fuelConsumed = i < 7 ? 20.0 : 40.0;
        heat.fuelStock = i == 0 ? 250.0 : 300.0; heat.fuelCapacity = 1000.0;
        heat.workers = 12.0; heat.workersMax = 15.0; heat.factor = 0.8;
        HeatSpanRingAdd(&g_heatHistory.span, &heat);
        if (i < HEAT_HISTORY_RENDER_DAYS) g_heatHistory.days[g_heatHistory.dayCount++] = heat;
        WaterRenderDay water = {};
        water.year = heat.year; water.day = heat.day; water.partial = !whole;
        water.rateValid = water.staffingValid = water.productivityValid = whole;
        water.rateM3PerDay = i == 0 ? 90.0 : 60.0; water.workers = 4.0; water.workersNeeded = 5.0;
        water.productivity = 0.8;
        heat.generatedGJ = water.rateM3PerDay; heat.workers = 4.0; heat.workersMax = 5.0;
        HeatSpanRingAdd(&g_waterHistory.span, &heat);
        if (i < WATER_HISTORY_RENDER_DAYS) g_waterHistory.days[g_waterHistory.dayCount++] = water;
    }
}

void DrawUtility(int type)
{
    Begin();
    if (type == HEAT_PLANT_TYPE) DrawHeatHistory(NULL, g_window);
    else DrawWaterHistory(NULL, g_window);
}

void Click(int type, float x, float y)
{
    g_clickX = x; g_clickY = y;
    DrawUtility(type);
    g_clickX = g_clickY = -1.0f;
    DrawUtility(type);
}

// The control tab whose label is `text`.
void ClickTab(int type, const wchar_t* text)
{
    DrawUtility(type);
    const DrawnText* label = Find(text);
    if (label) Click(type, label->x + 7.0f * g_dpiNow, label->y + 11.0f * g_dpiNow);
}

void Utilities()
{
    static const int types[3] = { HEAT_PLANT_TYPE, 97, 98 };
    static const char* const names[3] = { "heat", "water", "sewage" };
    char name[96];
    for (int i = 0; i < 3; ++i)
    {
        const int type = types[i];
        SetDpi(1.0f);
        memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
        BuildUtilities(type);
        OpenWindow(type);
        Away();
        DrawUtility(type);
        bool summary = type == HEAT_PLANT_TYPE
            ? Shown(L"Fuel for ~12 days: 250.0 t stored, 20.0 t burned per day")
            : Shown(L"Latest: 90.0 m3/day (31-day avg: 61.0 m3/day)");
        sprintf_s(name, "%s_summary_is_there_before_the_panel_is_opened", names[i]);
        Check(name, summary && !Shown(L"This month"));

        // Open it. A trailing year of 200 days comes from the ring, in buckets of four.
        const DrawnText* title = Find(type == HEAT_PLANT_TYPE ? L"Heating history"
                                      : type == 97 ? L"Water treatment history" : L"Sewage treatment history");
        const float buttonX = At<float>(g_window, W_X) + At<float>(g_window, W_OFFX) + 10.0f;
        sprintf_s(name, "%s_history_button_on_left", names[i]);
        Check(name, g_controlCount == 1 && g_controls[0].x == buttonX);
        Click(type, buttonX, title ? title->y + 11.0f : 0.0f);
        sprintf_s(name, "%s_year", names[i]);
        Dump(name);
        bool clear = NothingOverlaps(name);
        bool controls = Shown(L"This month") && Shown(L"Last month") && Shown(L"All") && Shown(L"Custom");
        sprintf_s(name, "%s_has_date_controls", names[i]);
        Check(name, controls && clear && Shown(L"history - 4-day averages") &&
                    Shown(L"(latest 4-day average)"));

        // This month is inside the daily tail.
        ClickTab(type, L"This month");
        sprintf_s(name, "%s_month", names[i]);
        Dump(name);
        clear = NothingOverlaps(name);
        sprintf_s(name, "%s_month_is_daily", names[i]);
        Check(name, clear && !Shown(L"-day average") && Shown(L"(latest complete day)"));

        // The point under the cursor: a day, the day without a record, and a bucket.
        const DrawnText* lane = Find(type == HEAT_PLANT_TYPE ? L"Heat generated  "
                                     : type == 97 ? L"Water processed  " : L"Sewage processed  ");
        float graphX = lane ? lane->x + 58.0f : 0.0f, graphY = lane ? lane->y + 50.0f : 0.0f;
        // July 1983 runs from day 181; the tail ends on day 200, twenty points on.
        PointAt(graphX + 463.0f, graphY);
        DrawUtility(type);
        bool today = Told(type == HEAT_PLANT_TYPE ? L"20. July 1983: 1" : L"20. July 1983: 90.0 m3/day");
        int marked = g_lineCount;
        PointAt(graphX + 464.0f * 9.0f / 19.0f, graphY);
        DrawUtility(type);
        bool missing = Told(L"10. July 1983: no full day data");
        sprintf_s(name, "%s_tooltip", names[i]);
        Dump(name);
        Away();
        DrawUtility(type);
        sprintf_s(name, "%s_tooltip_names_the_day_and_value", names[i]);
        Check(name, today && marked > g_lineCount && !Told(L"July 1983"));
        sprintf_s(name, "%s_tooltip_says_when_a_day_is_missing", names[i]);
        Check(name, missing);
        ClickTab(type, L"All");
        PointAt(graphX + 463.0f, graphY);
        DrawUtility(type);
        sprintf_s(name, "%s_tooltip_gives_the_coverage_of_a_bucket", names[i]);
        // The last bucket is cut off at the last day there is.
        Check(name, Told(L"20. July 1983") && Told(L": avg ") && Told(L" of 4 days recorded)"));

        // At twice the scale the lanes that do not fit are named, and the rest keep apart.
        SetDpi(2.0f);
        OpenWindow(type);
        Away();
        DrawUtility(type);
        sprintf_s(name, "%s_large", names[i]);
        Dump(name);
        clear = NothingOverlaps(name);
        float grown = At<float>(g_window, W_BOTTOM) - 600.0f;
        sprintf_s(name, "%s_fits_at_twice_the_scale", names[i]);
        Check(name, clear && grown > 0.0f && grown <= 1200.0f &&
                    (type != HEAT_PLANT_TYPE || Shown(L"not enough room")));
    }

    SetDpi(1.0f);
    // A plant without a history yet says so, and one of another kind gets nothing at all.
    OpenWindow(97);
    g_haveWater = false;
    DrawUtility(97);
    Check("a_new_water_plant_says_it_is_collecting", Shown(L"Water treatment history") &&
          Shown(L"Collecting...") && At<float>(g_window, W_BOTTOM) > 600.0f);
    g_haveWater = true;
    bool silent = true;
    static const int others[4] = { 6, 70, 96, 99 };
    for (int i = 0; i < 4; ++i)
    {
        OpenWindow(others[i]);
        DrawUtility(97);
        silent = silent && !g_textCount && At<float>(g_window, W_BOTTOM) == 600.0f;
    }
    OpenWindow(97);
    g_window[W_HIDDEN] = 1;
    DrawUtility(97);
    Check("no_other_window_gets_a_water_panel", silent && !g_textCount);

    // Without the controls there is no selection, and everything is shown: the ring, although
    // it has fewer frames than the daily tail.
    BuildUtilities(97);
    OpenWindow(97);
    FindChartInteraction(1, 1, 1, 10)->expanded = 1;
    g_statsRuntimeFeatures.dateControls = 0;
    DrawUtility(97);
    Check("without_controls_the_whole_archive_is_shown", Shown(L"history - 4-day averages") &&
          !Shown(L"This month"));
    g_statsRuntimeFeatures.dateControls = 1;

    // Summer: nothing burned, so no number of days. And three days' worth is a warning.
    BuildUtilities(97);
    OpenWindow(HEAT_PLANT_TYPE);
    for (int i = 0; i < g_heatHistory.dayCount; ++i) g_heatHistory.days[i].fuelConsumed = 0.0;
    DrawUtility(HEAT_PLANT_TYPE);
    bool idle = Shown(L"250.0 t fuel stored, none burned in last 7 days");
    for (int i = 0; i < g_heatHistory.dayCount; ++i) g_heatHistory.days[i].fuelConsumed = 100.0;
    DrawUtility(HEAT_PLANT_TYPE);
    const DrawnText* low = Find(L"Fuel for ~2.5 days");
    Check("runway_needs_a_burn_and_warns_when_short", idle && low && low->colour == PANEL_LABEL_COLOUR);
    // The latest day is still open or was not recorded whole: the one before it counts.
    HeatRenderDay* newest = &g_heatHistory.days[g_heatHistory.dayCount - 1];
    newest->fuelStockValid = newest->fuelConsumedValid = 0;
    newest->fuelStock = 0.0;
    DrawUtility(HEAT_PLANT_TYPE);
    Check("runway_skips_an_unfinished_day", Shown(L"Fuel for ~3.0 days: 300.0 t"));
}

// --- warehouse ------------------------------------------------------------------------------

StorageRenderBuilding g_store;
const int GOODS = 13;

void BuildStore()
{
    memset(&g_store, 0, sizeof(g_store));
    g_store.loadState = 1; g_store.logicalId = 1; g_store.generation = 1;
    g_store.resourceCount = GOODS + 1;
    for (int r = 0; r <= GOODS; ++r)
    {
        g_store.resources[r].key = (unsigned long long)r + 1;
        g_store.resources[r].unitKind = STORAGE_UNIT_MASS;
        sprintf_s(g_store.resources[r].name, sizeof(g_store.resources[r].name), "good_%c", 'a' + r);
    }
    long long last = 1983 * 365 + 200;
    for (int i = 199; i >= 0; --i)
    {
        long long ordinal = last - i;
        static StorageRenderDay day;
        memset(&day, 0, sizeof(day));
        day.year = (int)(ordinal / 365); day.day = (int)(ordinal % 365); day.complete = 1;
        for (int r = 0; r < GOODS; ++r)
        {
            day.values[r].present = 1;
            day.values[r].capacity = 100.0;
            day.values[r].quantity = 80.0 - r * 5.0;
        }
        // Good B is empty one day in four - never a whole bucket of days - and good C is
        // full on half of them. The last good, N, was never here.
        if (ordinal % 4 == 0) day.values[1].quantity = 0.0;
        if (ordinal % 2 == 0) day.values[2].quantity = 97.0;
        day.values[GOODS].present = 1;
        day.values[GOODS].capacity = 100.0;
        StorageSpanRingAdd(&g_store, &day);
        if (i < STORAGE_RENDER_DAYS) g_store.days[g_store.dayCount++] = day;
    }
}

float DrawStore(bool interactive = true)
{
    Begin();
    float bottom = 600.0f;
    bool ok = StatsRenderDrawStorageHistory(g_window, g_window, &g_store, interactive, &bottom);
    return ok ? bottom : -1.0f;
}

void SharedStorage()
{
    SetDpi(1.0f);
    OpenWindow(5);
    Away();
    memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
    memset(&g_store, 0, sizeof(g_store));
    g_store.loadState = g_store.logicalId = g_store.generation = 1;
    g_store.resourceCount = 1;
    g_store.resources[0].unitKind = STORAGE_UNIT_MASS;
    strcpy_s(g_store.resources[0].name, 64, "waste_plastic");
    g_store.dayCount = 2;
    const double capacities[] = { 0.0, 0.001, 1.0 };
    bool honest = true;
    for (double capacity : capacities)
    {
        for (int i = 0; i < 2; ++i)
        {
            StorageRenderDay& day = g_store.days[i];
            day.year = 1983; day.day = 180 + i; day.complete = 1;
            day.values[0].present = 1;
            day.values[0].quantity = 0.4;
            day.values[0].capacity = capacity;
        }
        honest = DrawStore(false) > 600.0f && honest;
        bool bar = false, scale = false;
        for (int i = 0; i < g_textCount; ++i)
            if (!wcscmp(g_texts[i].text, L"0.4")) scale = true;
        for (int i = 0; i < g_lineCount; ++i)
            if (g_lines[i].thickness == 4.0f && g_lines[i].x1 - g_lines[i].x0 == 44.0f) bar = true;
        if (capacity == 1.0)
            honest = honest && bar && Shown(L"Waste Plastic  0.4 / 1.0 t  (40% full)");
        else
            honest = honest && !bar && scale && Shown(L"Waste Plastic  0.4 t") && !Shown(L"% full") &&
                     !Shown(L"Most often full:");
    }
    Check("shared_storage_has_no_invented_capacity", honest);
}

void Storage()
{
    SetDpi(1.0f);
    memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
    BuildStore();
    OpenWindow(5);
    Away();
    float bottom = DrawStore();
    Dump("storage_first_page");
    bool clear = NothingOverlaps("storage_first_page");
    Check("storage_summary_counts_days_not_buckets", Shown(L"4-day averages") &&
          Shown(L"Most often empty: Good B, 25% of days  |  Most often full: Good C, 50% of days"));
    Check("storage_first_page_has_five_goods", clear && bottom > 600.0f && Shown(L"Goods 1-5 of 13") &&
          Shown(L"1 hidden") && !Shown(L"not shown"));

    // Every good is on exactly one page, and there is no turning past either end.
    bool seen[GOODS] = {}, once = true;
    int pages = 0;
    for (; pages < 8; ++pages)
    {
        bottom = DrawStore();
        for (int r = 0; r < GOODS; ++r)
        {
            wchar_t label[32];
            swprintf_s(label, 32, L"Good %c  ", L'A' + r);
            if (!Shown(label)) continue;
            once = once && !seen[r];
            seen[r] = true;
        }
        const DrawnText* text = Find(L"Goods ");
        float next = text ? text->x + 172.0f : 0.0f, row = text ? text->y + 10.0f : 0.0f;
        bool more = false;
        for (int i = 0; i < g_controlCount; ++i)
            if (g_controls[i].x == next && g_controls[i].y == row) more = true;
        if (!more) break;
        g_clickX = next; g_clickY = row;
        DrawStore();
        g_clickX = g_clickY = -1.0f;
    }
    for (int r = 0; r < GOODS; ++r) once = once && seen[r];
    Dump("storage_last_page");
    clear = NothingOverlaps("storage_last_page");
    Check("storage_pages_reach_every_good_once", once && clear && pages == 2 && Shown(L"Goods 11-13 of 13"));
    const DrawnText* text = Find(L"Goods ");
    g_clickX = text ? text->x - 28.0f : 0.0f; g_clickY = text ? text->y + 10.0f : 0.0f;
    DrawStore();
    g_clickX = g_clickY = -1.0f;
    DrawStore();
    Check("storage_pages_turn_back", Shown(L"Goods 6-10 of 13"));

    // Fewer goods than before, on a page that no longer exists.
    g_store.resourceCount = 7;
    ChartInteractionState* state = FindChartInteraction(1, 1, 1, 2);
    state->seriesPage = 2;
    DrawStore();
    bool clamped = Shown(L"Goods 6-7 of 7");
    g_store.resourceCount = 5;
    DrawStore();
    Check("storage_page_follows_the_goods", clamped && Shown(L"Good A  ") && !Shown(L"Goods "));
    BuildStore();
    DrawStore(false);
    Check("storage_without_controls_says_what_is_missing", Shown(L"+8 resources not shown") && !Shown(L"Goods 1"));

    // The same when the game's control is not there to turn a page with.
    g_interactionEnabled = 0;
    DrawStore();
    Check("storage_does_not_page_without_the_games_control",
          Shown(L"+8 resources not shown") && !Shown(L"Goods 1"));
    g_interactionEnabled = 1;

    state->seriesPage = 0;
    DrawStore();
    // Good C reads the most in stock on the latest day, B nothing at all.
    const DrawnText* lane = Find(L"Good C  ");
    PointAt(lane ? lane->x + 58.0f + 100.0f : 0.0f, lane ? lane->y + 50.0f : 0.0f);
    DrawStore();
    Dump("storage_tooltip");
    Check("storage_tooltip_has_date_value_and_days", Told(L"(4 of 4 days recorded)") &&
          Told(L"Empty 0 d, full 100 d (of 200 days).") && Told(L"daily average stock, not daily flow"));
    Away();

    // Nothing was ever wrong with these two.
    BuildStore();
    g_store.resourceCount = 1;
    DrawStore();
    Check("storage_summary_can_be_quiet", Shown(L"No good stayed empty or full all day"));
    SetDpi(2.0f);
    BuildStore();
    OpenWindow(5);
    bottom = DrawStore();
    Dump("storage_large");
    Check("storage_fits_at_twice_the_scale", bottom > 600.0f && bottom <= 1800.0f &&
          NothingOverlaps("storage_large"));
    SetDpi(1.0f);
}

// --- factory --------------------------------------------------------------------------------

StatsRenderFactoryRef g_mill;

StatsRenderDailyFrame MillDay(int ordinal)
{
    StatsRenderDailyFrame day = {};
    day.year = ordinal / 365; day.day = ordinal % 365;
    day.acceptedOutputCount = 1; day.acceptedOutputs[0].quantity = 6.0f;
    day.stockOutputCount = 1; day.stockOutputs[0].quantity = 10.0f; day.stockOutputs[0].capacity = 100.0f;
    day.stockInputCount = 2;
    day.stockInputs[0].descriptorSlot = 0; day.stockInputs[0].quantity = 50.0f;
    day.stockInputs[1].descriptorSlot = 1; day.stockInputs[1].quantity = 50.0f;
    day.workers = 95.0f; day.workersNeeded = 100.0f; day.factor = 0.95f;
    day.powerAvailability = 100.0f; day.auxiliaryElectricity = -1.0f;
    return day;
}

bool PrepareFactory()
{
    memset(&g_mill, 0, sizeof(g_mill));
    g_mill.building = g_building;
    g_mill.loadState = 1; g_mill.logicalId = 1; g_mill.generation = 1;
    g_mill.outputCount = 1; g_mill.inputCount = 3;
    strcpy_s(g_mill.outputs[0].name, 64, "steel");
    strcpy_s(g_mill.inputs[0].name, 64, "iron");
    strcpy_s(g_mill.inputs[1].name, 64, "coal");
    strcpy_s(g_mill.inputs[2].name, 64, "eletric");
    g_mill.inputs[2].unitKind = STATS_UNIT_ELECTRIC;
    g_mill.outputs[0].unitKind = g_mill.inputs[0].unitKind = g_mill.inputs[1].unitKind = STATS_UNIT_MASS;
    g_mill.outputs[0].nominalRate = 10.0f;
    g_mill.inputs[0].nominalRate = 20.0f; g_mill.inputs[1].nominalRate = 40.0f;
    g_mill.inputs[2].nominalRate = 5.0f;

    // The whole panel: thirty days, on eleven of them coal short, on nine too few workers.
    SetDpi(1.0f);
    memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
    OpenWindow(FACTORY_TYPE);
    StatsRenderResetHistory(1);
    StatsRenderPublishFactories(&g_mill, 1);
    static StatsRenderDailyFrame days[30];
    for (int i = 0; i < 30; ++i)
    {
        days[i] = MillDay(1983 * 365 + 171 + i);
        if (i < 11) days[i].stockInputs[1].quantity = 0.0f;
        else if (i < 20) days[i].workers = 40.0f;
    }
    FindChartInteraction(1, 1, 1, 1)->expanded = 1;
    StatsRenderHistoryRequest request = {};
    Away();
    Begin();
    DrawFactorySparkline(NULL, g_window);
    return StatsRenderTakeHistoryRequest(&request) &&
        StatsRenderReplaceHistory(&request, 1983 * 365 + 171, 1983 * 365 + 200, days, 30) ==
            STATS_HISTORY_REPLACE_APPLIED;
}

void Factory(bool answered)
{
    // Each condition alone, then the order they are taken in.
    unsigned inputs = 9;
    StatsRenderDailyFrame day = MillDay(0);
    bool none = StatsFactoryDayLimit(&g_mill, &day, &inputs) == FACTORY_LIMIT_NONE && inputs == 0;
    day.factor = 0.0f;
    bool each = StatsFactoryDayLimit(&g_mill, &day, NULL) == FACTORY_LIMIT_IDLE;
    day.workers = 80.0f;
    each = each && StatsFactoryDayLimit(&g_mill, &day, NULL) == FACTORY_LIMIT_WORKERS;
    day.powerAvailability = 60.0f;
    each = each && StatsFactoryDayLimit(&g_mill, &day, NULL) == FACTORY_LIMIT_POWER;
    day.stockInputs[1].quantity = 3.9f; // a tenth of a workday is 4
    each = each && StatsFactoryDayLimit(&g_mill, &day, &inputs) == FACTORY_LIMIT_INPUT_SHORT && inputs == 2;
    day.stockInputs[0].quantity = 0.5f; // and iron as well
    each = each && StatsFactoryDayLimit(&g_mill, &day, &inputs) == FACTORY_LIMIT_INPUT_SHORT && inputs == 3;
    day.stockOutputs[0].quantity = 95.0f;
    each = each && StatsFactoryDayLimit(&g_mill, &day, &inputs) == FACTORY_LIMIT_OUTPUT_FULL && inputs == 0;
    StatsRenderDailyFrame unknown = {};
    unknown.workers = unknown.factor = 1.0f;
    unknown.powerAvailability = -1.0f;
    Check("factory_day_is_judged_once", none && each &&
          StatsFactoryDayLimit(&g_mill, &unknown, NULL) == FACTORY_LIMIT_NONE);

    Begin();
    DrawFactorySparkline(NULL, g_window);
    Dump("factory");
    bool clear = NothingOverlaps("factory");
    Check("factory_says_what_held_it_back", answered && clear &&
          Shown(L"Bottleneck: low on Coal (11 of 30 days)"));
    const DrawnText* line = Find(L"Bottleneck");
    PointAt(line ? line->x + 30.0f : 0.0f, line ? line->y + 8.0f : 0.0f);
    Begin();
    DrawFactorySparkline(NULL, g_window);
    Check("factory_limit_tooltip_has_the_counts",
          Told(L"Days: full 0, low input 11, power 0, workers 9, idle 0, clear 10."));
    const DrawnText* workers = Find(L"Workers  ");
    PointAt(workers ? workers->x + 1.0f : 0.0f, workers ? workers->y + 40.0f : 0.0f);
    Begin();
    DrawFactorySparkline(NULL, g_window);
    Dump("factory_tooltip");
    Check("factory_lane_tooltip_names_the_day", Told(L"21. June 1983: 95 %") && Told(L"Workers on site (daily average)"));
    Away();

    // Frames of several days carry counts. Their averages would have said nothing was wrong.
    StatsRenderDailyFrame weeks[2] = { MillDay(1983 * 365), MillDay(1983 * 365 + 8) };
    weeks[0].observedDays = 8; weeks[0].limitDays[FACTORY_LIMIT_INPUT_SHORT] = 3;
    weeks[0].inputShortDays[0] = 3; weeks[0].limitDays[FACTORY_LIMIT_NONE] = 5;
    weeks[1].observedDays = 6; weeks[1].limitDays[FACTORY_LIMIT_INPUT_SHORT] = 4;
    weeks[1].inputShortDays[0] = 4; weeks[1].limitDays[FACTORY_LIMIT_NONE] = 2;
    FactoryLimitSummary summary = SummariseFactoryLimits(&g_mill, weeks, 2);
    Check("factory_multi_day_frames_count_their_days", summary.days == 14 &&
          summary.main == FACTORY_LIMIT_INPUT_SHORT && summary.inputSlot == 0 &&
          summary.limitDays[FACTORY_LIMIT_INPUT_SHORT] == 7);

    // Ten days: iron short on three, coal on two, four without enough workers, one clear.
    static StatsRenderDailyFrame split[10];
    auto line_ = [&](const StatsRenderDailyFrame* frames, int count)
    {
        Begin();
        DrawFactoryLimitLine(&g_mill, frames, count, g_font[1], 0.0f, 0.0f, 1.0f);
    };
    auto note = [&](const StatsRenderDailyFrame* frames, int count, const wchar_t* part)
    {
        g_ttFrameEnabled = g_frameCursorValid = true;
        g_ttDomain = TT_DOMAIN_FACTORY;
        g_frameCursorX = g_frameCursorY = 5.0f;
        line_(frames, count);
        return wcsstr(g_ttNote, part) != NULL;
    };
    for (int i = 0; i < 10; ++i)
    {
        split[i] = MillDay(1984 * 365 + i);
        if (i < 5) split[i].stockInputs[i < 3 ? 0 : 1].quantity = 0.0f;
        else if (i < 9) split[i].workers = 40.0f;
    }
    line_(split, 10);
    bool general = Shown(L"Bottleneck: low inputs (5 of 10 days)") && !Shown(L"Iron") && !Shown(L"Coal");
    Check("factory_split_shortage_names_no_single_good", general &&
          note(split, 10, L"Short inputs (days): Iron 3, Coal 2."));
    // Iron is short on all five, coal on two of them as well: iron can be named.
    split[3].stockInputs[0].quantity = split[4].stockInputs[0].quantity = 0.0f;
    line_(split, 10);
    Check("factory_input_short_on_every_day_is_named",
          Shown(L"Bottleneck: low on Iron (5 of 10 days)") &&
          note(split, 10, L"Short inputs (days): Iron 5, Coal 2."));
    for (int i = 0; i < 3; ++i) split[i].stockInputs[1].quantity = 0.0f;
    line_(split, 10);
    Check("factory_two_inputs_always_short_are_not_one", Shown(L"Bottleneck: low inputs (5 of 10 days)"));
    // The same split in frames of several days.
    StatsRenderDailyFrame binned[2] = { MillDay(1984 * 365), MillDay(1984 * 365 + 8) };
    binned[0].observedDays = 8; binned[0].limitDays[FACTORY_LIMIT_INPUT_SHORT] = 5;
    binned[0].inputShortDays[0] = 3; binned[0].inputShortDays[1] = 2;
    binned[0].limitDays[FACTORY_LIMIT_WORKERS] = 3;
    binned[1].observedDays = 2; binned[1].limitDays[FACTORY_LIMIT_WORKERS] = 1;
    binned[1].limitDays[FACTORY_LIMIT_NONE] = 1;
    line_(binned, 2);
    general = Shown(L"Bottleneck: low inputs (5 of 10 days)") &&
              note(binned, 2, L"Short inputs (days): Iron 3, Coal 2.");
    binned[0].inputShortDays[0] = 5; binned[0].inputShortDays[1] = 0;
    line_(binned, 2);
    Check("factory_split_shortage_in_multi_day_frames", general &&
          Shown(L"Bottleneck: low on Iron (5 of 10 days)"));

    // A frame of four days on one of which the stock was read.
    StatsRenderDailyFrame sparse[2] = { MillDay(1984 * 365), MillDay(1984 * 365 + 4) };
    for (int i = 0; i < 2; ++i)
    {
        sparse[i].observedDays = 4;
        sparse[i].stockInputs[0].observedDays = i ? 3 : 1;
    }
    RenderDay series[2] = {};
    double most = 0.0, latest = 0.0;
    CopyActualSeries(sparse, 2, false, true, 0, series, 1.0, &most, &latest);
    TooltipSetRange(4, 1984 * 365, 1984 * 365 + 7);
    g_ttHave = true;
    TooltipHitPoint(series, 2, 0.0f, 0.0f, 100.0f, 50.0f, 1.0f, L"t", 0);
    Check("factory_coverage_is_that_of_the_metric", wcsstr(g_ttPoint, L"1 of 4 days recorded") != NULL);
    Away();

    StatsRenderDailyFrame fine = MillDay(1983 * 365);
    Begin();
    float height = DrawFactoryLimitLine(&g_mill, &fine, 1, g_font[1], 0.0f, 0.0f, 1.0f);
    bool quiet = height > 0.0f && Shown(L"No bottleneck on 1 of 1 days");
    Begin();
    Check("factory_without_a_limit_says_so", quiet &&
          DrawFactoryLimitLine(&g_mill, &fine, 0, g_font[1], 0.0f, 0.0f, 1.0f) == 0.0f && !g_textCount);
}

// --- a month of a long archive --------------------------------------------------------------

// `days` complete days up to July 20, 1984. Everything is 100 (gravel: 50 of 100) from day
// `first` to day `last` of 1984 and zero on every other day.
void BuildMonth(int days, int first, int last, int kind)
{
    memset(&g_store, 0, sizeof(g_store));
    memset(&g_heatHistory, 0, sizeof(g_heatHistory));
    memset(&g_waterHistory, 0, sizeof(g_waterHistory));
    g_store.loadState = g_heatHistory.loadState = g_waterHistory.loadState = 1;
    g_store.logicalId = g_heatHistory.logicalId = g_waterHistory.logicalId = 1;
    g_store.generation = g_heatHistory.generation = g_waterHistory.generation = 1;
    g_waterHistory.treatmentKind = kind;
    g_store.resourceCount = 1;
    g_store.resources[0].key = 1;
    g_store.resources[0].unitKind = STORAGE_UNIT_MASS;
    strcpy_s(g_store.resources[0].name, 64, "gravel");
    const long long end = 1984 * 365 + 200;
    for (long long ordinal = end - days + 1; ordinal <= end; ++ordinal)
    {
        const bool inside = ordinal >= 1984 * 365 + first && ordinal <= 1984 * 365 + last;
        static StorageRenderDay stock;
        memset(&stock, 0, sizeof(stock));
        stock.year = (int)(ordinal / 365); stock.day = (int)(ordinal % 365); stock.complete = 1;
        stock.values[0].present = 1;
        stock.values[0].capacity = 100.0;
        stock.values[0].quantity = inside ? 50.0 : 0.0;
        StorageSpanRingAdd(&g_store, &stock);
        if (end - ordinal < STORAGE_RENDER_DAYS) g_store.days[g_store.dayCount++] = stock;
        HeatRenderDay heat = {};
        heat.year = stock.year; heat.day = stock.day;
        heat.generatedValid = heat.fuelConsumedValid = heat.fuelStockValid = heat.staffingValid =
            heat.factorValid = 1;
        heat.generatedGJ = inside ? 100.0 : 0.0;
        HeatSpanRingAdd(&g_heatHistory.span, &heat);
        if (end - ordinal < HEAT_HISTORY_RENDER_DAYS) g_heatHistory.days[g_heatHistory.dayCount++] = heat;
        WaterRenderDay water = {};
        water.year = stock.year; water.day = stock.day;
        water.rateValid = water.staffingValid = water.productivityValid = 1;
        water.rateM3PerDay = heat.generatedGJ;
        HeatSpanRingAdd(&g_waterHistory.span, &heat);
        if (end - ordinal < WATER_HISTORY_RENDER_DAYS)
            g_waterHistory.days[g_waterHistory.dayCount++] = water;
    }
}

void Select(int domain, int preset, int first, int last)
{
    ChartInteractionState* state = FindChartInteraction(1, 1, 1, domain);
    state->expanded = 1;
    state->datePreset = preset;
    state->customStartOrdinal = 1984 * 365 + first;
    state->customEndOrdinal = 1984 * 365 + last;
}

// A compact trace is independent of the full chart's range. Exercise actual
// graph submissions and text, including unequal date spacing and a gap.
void MineSparkline()
{
    const StatsRuntimeFeatures saved = g_statsRuntimeFeatures;
    g_statsRuntimeFeatures.fullChart = 0;
    static MineRenderBuilding mine;
    mine.logicalId = 15;
    mine.unitKind = STATS_UNIT_MASS;
    strcpy_s(mine.resource, sizeof(mine.resource), "coal");
    mine.dayCount = 4;
    for (int i = 0; i < mine.dayCount; ++i)
    {
        MineRenderDay& day = mine.days[i];
        day.year = 1984;
        day.day = i == 0 ? 0 : i == 1 ? 2 : i == 2 ? 6 : 10;
        day.extractedValid = day.complete = 1;
        day.extracted = i == 1 ? 12.375 : (double)i;
    }
    float bottom = 0;
    auto draw = [&](int hover = 1) {
        Begin();
        return StatsRenderDrawMineHistory(g_window, g_window, &mine, hover, 0, &bottom);
    };
    Away();
    bool placed = true, clear = true, plain = true;
    for (int i = 0; i < 5; ++i)
    {
        const float dpi = 1.0f + (i % 3) * 0.5f;
        SetDpi(dpi);
        OpenWindow(7);
        // Also shift the right edge to catch a fixed X that happens to fit at 665.
        const float width = (i >= 3 ? 720.0f : 665.0f) * dpi;
        At<float>(g_window, W_WIDTH) = width;
        // Last pass: offX hasn't caught up with width, so the physical frame wins.
        if (i != 4) At<float>(g_window, W_OFFX) = 27.5f * dpi - width * 0.5f;
        At<float>(g_window, W_OFFY) = 23.0f * dpi;
        const float x = At<float>(g_window, W_X) + At<float>(g_window, W_OFFX);
        const float y = At<float>(g_window, W_Y) + At<float>(g_window, W_OFFY);
        const float right = i == 4 ? FrameRight() - 46 * dpi : x + width - 90 * dpi;
        const bool drawn = draw();
        const DrawnText* label = Find(L"Extraction");
        const bool visible = drawn && label && g_lineCount > 0;
        placed &= visible && label->y >= y + 59 * dpi && label->y + label->height < y + 81 * dpi &&
            g_lines[0].x0 == right - 130 * dpi && g_lines[g_lineCount - 1].x1 == right;
        clear &= visible && InsideTheFrame("mine") && label->x >= x + 440 * dpi;
        plain &= visible && g_lineCount == 3 && g_textCount == 1 && bottom == 600.0f;
        for (int j = 0; j < g_lineCount; ++j)
        {
            const Line& line = g_lines[j];
            plain &= line.y0 >= y + 81 * dpi && line.y1 >= y + 81 * dpi;
            clear &= line.x0 >= x + 440 * dpi && line.x1 + 2 * dpi < TextRight() &&
                     line.y0 + 2 * dpi < y + 105 * dpi && line.y1 + 2 * dpi < y + 105 * dpi;
        }
    }
    Check("mine_spark_right_anchored", placed);
    Check("mine_spark_clear_of_scrollbar_and_workers", clear);
    Check("mine_spark_has_no_rule_or_growth", plain);

    SetDpi(1.0f);
    OpenWindow(7);
    const float left = At<float>(g_window, W_X) + At<float>(g_window, W_OFFX) + 445;
    At<float>(g_window, W_WIDTH) = 0;
    Check("mine_spark_before_frame_pass", draw() && g_lineCount == 3 && g_lines[0].x0 == left);
    At<float>(g_window, W_WIDTH) = 665;
    PointAt(left + 26, 50 + 90);
    draw();
    const bool exact = Told(L"3. January 1984: 12.375 t/day");
    draw(0);
    Check("mine_tooltips_off_keeps_only_the_trace", !g_ttHave && !Told(L"January") && g_lineCount == 3);
    mine.days[2].extractedValid = 0;
    PointAt(left + 78, 50 + 90);
    draw();
    const bool missing = Told(L"7. January 1984: no full day data");
    // The detailed chart uses multi-day averages. Its refill must not change
    // the day and value already hit on the compact trace.
    for (int i = 0; i <= 210; ++i) MineSpanRingAdd(&mine.span, 1983, i, 1, 99.0);
    g_statsRuntimeFeatures.fullChart = 1;
    PointAt(left + 26, 50 + 90);
    draw();
    Check("mine_spark_daily_date_and_tonnes", exact && missing && bottom > 600 &&
          Shown(L"day averages") && Told(L"3. January 1984: 12.375 t/day"));
    Away();

    g_statsRuntimeFeatures = saved;
}

// Last: deliberately trip each builder's permanent drawing-fault switch.
void BuilderHooks(const TsmHost& host)
{
    SetDpi(1.0f);
    Away();
    // The extraction builder serves several families. Capture the actual hook
    // on a blank fake image; with no published history only mines can collect.
    static void (*panel)(void*, void*);
    static TsmHost fake;
    fake = host;
    fake.installInlineHook = [](void*, void* hook, void** original, const unsigned char*, size_t, const char*) {
        panel = (void (*)(void*, void*))hook;
        *original = (void*)+[](void*, void*) {};
        return 1;
    };
    MineRenderConfig config = {};
    config.hookEnabled = 1;
    config.depositMask = 0xFFFFFFFFu; // even a permissive ini cannot admit forestry
    config.expect = g_image + 0x7C4190;
    config.expectLength = 14;
    MineRenderInit(&fake, g_image, (void*)FakePrint, &config);
    Check("mine_render_off_skips_the_hook", !MineRenderInstall() && !panel);
    config.renderEnabled = 1;
    MineRenderInit(&fake, g_image, (void*)FakePrint, &config);
    const bool ready = MineRenderInstall() && panel;
    g_statsRuntimeFeatures.fullChart = 0;
    auto draws = [&](int type, int deposit, int hidden = 0) {
        OpenWindow(type);
        At<int>(g_type, 0x370) = deposit;
        At<unsigned char>(g_window, W_HIDDEN) = (unsigned char)hidden;
        Begin();
        if (ready) panel(g_window, g_window);
        return g_textCount || g_lineCount;
    };
    Check("mine_spark_coal_collects_without_growth", ready && draws(7, 2) && Shown(L"Extraction") &&
          Shown(L"Collecting...") && MineRenderGetHealth().panelsDrawn == 1 && At<float>(g_window, W_BOTTOM) == 600);
    Check("mine_spark_excludes_forestry_and_wells", ready && !draws(7, 4) && !draws(7, 8) &&
          !draws(0x5C, 2) && !draws(0x5C, 9) && !draws(7, 2, 1));

    // Test a readable primary type followed by a lost subtype or deposit field too.
    auto pages = (unsigned char*)VirtualAlloc(NULL, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD old;
    if (!pages || !VirtualProtect(pages + 4096, 4096, PAGE_NOACCESS, &old))
    {
        Check("builder_fault_page", false);
        if (pages) VirtualFree(pages, 0, MEM_RELEASE);
        return;
    }
    unsigned char* gone = pages + 4096;
    static int queries, faults;
    fake.readablePtr = [](const void* p, size_t n) { ++queries; return Readable_(p, n); };
    fake.faultFilter = [](const char*, void*) -> long { ++faults; return EXCEPTION_EXECUTE_HANDLER; };
    g_host = &fake;
    g_subjectTraceDone = 1; // diagnostic tracing has its own guard
    auto exercise = [&](int type, void (*draw)(void*, void*), const wchar_t* heading) {
        if (!draw) return false;
        queries = faults = 0;
        const int extraField = type == 7 ? 0x370 : type == 5 ? T_BUILDING_SUBTYPE : 0;
        for (int level = 0; level < (extraField ? 4 : 3); ++level)
        {
            OpenWindow(type);
            Begin();
            if (level == 1) At<void*>(g_window, W_BUILDING) = gone;
            if (level == 2) At<void*>(g_building, B_TYPEDESC) = gone;
            if (level == 3)
            {
                At<void*>(g_building, B_TYPEDESC) = gone - extraField;
                At<int>(gone - extraField, T_BUILDING_TYPE) = type;
            }
            draw(g_window, level == 0 ? gone : g_window);
            if (faults || g_textCount || g_lineCount || At<float>(g_window, W_BOTTOM) != 600) return false;
            OpenWindow(type);
            At<int>(g_type, 0x370) = 2;
            draw(g_window, g_window);
            if (queries || faults || !Shown(heading)) return false;
        }
        Begin();
        g_printLeftUnicode = FaultingPrint;
        draw(g_window, g_window);
        g_printLeftUnicode = FakePrint;
        Begin();
        draw(g_window, g_window);
        return !queries && faults == 1 && !g_textCount && !g_lineCount && At<float>(g_window, W_BOTTOM) == 600;
    };
    Check("mine_subject_and_draw_faults", ready && exercise(7, panel, L"Extraction") &&
          MineRenderGetHealth().renderFaults == 1 && !MineRenderGetHealth().renderEnabled);
    StorageRenderInit(&fake, g_image, (void*)FakePrint, 1, 1, 0);
    Check("storage_subject_and_draw_faults", StorageRenderInstall() && exercise(5, panel, L"Daily-average storage history") &&
          StorageRenderGetHealth().renderFaults == 1 && !StorageRenderGetHealth().renderEnabled);
    StationRenderInit(&fake, g_image, (void*)FakePrint, 1, 1, 0);
    Check("station_subject_and_draw_faults", StationRenderInstall() && exercise(1, panel, L"Station history") &&
          StationRenderGetHealth().renderFaults == 1 && !StationRenderGetHealth().renderEnabled);
    g_statsRuntimeFeatures.fullChart = 1;
    BuildUtilities(97);
    Check("factory_subject_and_draw_faults", exercise(FACTORY_TYPE, DrawFactoryPanel, L"Output") && !g_renderEnabled);
    Check("heat_subject_and_draw_faults", exercise(HEAT_PLANT_TYPE, DrawFactoryPanel, StatsText(STATS_TEXT_HEATING_HISTORY)) &&
          g_heatRenderEnabled == -1);
    Check("water_subject_and_draw_faults", exercise(97, DrawFactoryPanel, StatsText(STATS_TEXT_WATER_HISTORY)) &&
          g_waterRenderEnabled == -1);
    VirtualFree(pages, 0, MEM_RELEASE);
}

void Months()
{
    static const int types[3] = { HEAT_PLANT_TYPE, 97, 98 };
    static const char* const names[3] = { "heat", "water", "sewage" };
    static const wchar_t* const latest[3] = { L"Heat generated  100.0 ", L"Water processed  100.0 ",
                                              L"Sewage processed  100.0 " };
    static const wchar_t* const lanes[3] = { L"Heat generated  ", L"Water processed  ",
                                             L"Sewage processed  " };
    static const int archives[3] = { 200, 1600, 3200 };
    static const int widths[3] = { 4, 32, 64 };
    char name[96];
    SetDpi(1.0f);
    Away();
    for (int a = 0; a < 3; ++a)
    {
        const int days = archives[a];
        memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
        BuildMonth(days, 151, 180, 97); // June 1 to 30
        bool binned = g_store.spanBucketWidth == widths[a] && g_heatHistory.span.bucketWidth == widths[a];

        // Last month, by its button. Every figure is June's and no other day's.
        OpenWindow(5);
        DrawStore();
        const DrawnText* tab = Find(L"Last month");
        g_clickX = tab ? tab->x + 7.0f : 0.0f; g_clickY = tab ? tab->y + 11.0f : 0.0f;
        DrawStore();
        g_clickX = g_clickY = -1.0f;
        DrawStore();
        sprintf_s(name, "storage_last_month_of_%d_days", days);
        Dump(name);
        bool clear = NothingOverlaps(name);
        const DrawnText* lane = Find(L"Gravel  50.0 / 100.0");
        bool june = Shown(L"Daily-average storage history") && Shown(L"1. June 1984") &&
                    Shown(L"30. June 1984") && Shown(L"No good stayed empty or full all day") &&
                    !Shown(L"Most often") && !Shown(L"no data") && !Shown(L"Shown: ");
        PointAt(lane ? lane->x + 58.0f + 463.0f : 0.0f, lane ? lane->y + 50.0f : 0.0f);
        DrawStore();
        Away();
        Check(name, binned && clear && lane && june && Told(L"30. June 1984: 50.0") &&
                    Told(L"Empty 0 d, full 0 d (of 30 days)."));
        for (int i = 0; i < 3; ++i)
        {
            BuildMonth(days, 151, 180, types[i]);
            OpenWindow(types[i]);
            Select(types[i] == HEAT_PLANT_TYPE ? 9 : 10, CHART_DEFAULT_DATE_PRESET, 0, 0);
            ClickTab(types[i], L"Last month");
            sprintf_s(name, "%s_last_month_of_%d_days", names[i], days);
            Dump(name);
            Check(name, NothingOverlaps(name) && Shown(latest[i]) && Shown(L"(latest complete day)") &&
                        Shown(L"30. June 1984") && !Shown(L"No full day") && !Shown(L"Shown: "));
        }

        // March is older than the daily tail. Its bins are shown, and the days they cover said.
        BuildMonth(days, 59, 89, 97);
        OpenWindow(5);
        Select(2, 4, 59, 89);
        DrawStore();
        sprintf_s(name, "storage_old_month_of_%d_days_says_what_it_covers", days);
        Dump(name);
        const long long width = widths[a];
        long long from = (1984 * 365 + 59) / width * width;
        long long to = (1984 * 365 + 89) / width * width + width - 1;
        wchar_t start[40], end[40], shown[160], share[64];
        FormatOrdinalDate(from, start, 40);
        FormatOrdinalDate(to, end, 40);
        swprintf_s(shown, 160, L"Shown: %ls - %ls (%d-day averages)", start, end, (int)width);
        const int covered = (int)(to - from + 1);
        swprintf_s(share, 64, L"Most often empty: Gravel, ~%.0f%% of days", (covered - 31) * 100.0 / covered);
        Check(name, NothingOverlaps(name) && Shown(shown) && Shown(share) && Shown(L"Gravel  ") &&
                    !Shown(L"no data"));
        for (int i = 0; i < 3; ++i)
        {
            BuildMonth(days, 59, 89, types[i]);
            OpenWindow(types[i]);
            Select(types[i] == HEAT_PLANT_TYPE ? 9 : 10, 4, 59, 89);
            DrawUtility(types[i]);
            sprintf_s(name, "%s_old_month_of_%d_days_says_what_it_covers", names[i], days);
            Dump(name);
            Check(name, NothingOverlaps(name) && Shown(shown) && Shown(lanes[i]) &&
                        !Shown(L"No full day"));
        }
    }
    // Mines and stations choose their days through the same filter.
    static MineRenderBuilding mine;
    memset(&mine, 0, sizeof(mine));
    mine.loadState = 1; mine.logicalId = 1; mine.generation = 1;
    mine.unitKind = STATS_UNIT_MASS;
    strcpy_s(mine.resource, sizeof(mine.resource), "gravel");
    for (int day = -1399; day <= 200; ++day)
    {
        long long ordinal = 1984 * 365 + day;
        MineRenderDay out = {};
        out.year = (int)(ordinal / 365); out.day = (int)(ordinal % 365);
        out.complete = out.extractedValid = 1;
        out.extracted = day >= 151 && day <= 180 ? 100.0 : 0.0;
        MineSpanRingAdd(&mine.span, out.year, out.day, 1, out.extracted);
        if (200 - day < MINE_HISTORY_RENDER_DAYS) mine.days[mine.dayCount++] = out;
    }
    OpenWindow(7);
    float bottom = 600.0f;
    Select(8, 1, 0, 0);
    Begin();
    bool drawn = StatsRenderDrawMineHistory(g_window, g_window, &mine, 1, 1, &bottom);
    bool exact = drawn && Shown(L"Gravel  100.0 ") && Shown(L"(latest day)") && !Shown(L"Shown: ");
    Select(8, 4, 59, 89);
    Begin();
    drawn = StatsRenderDrawMineHistory(g_window, g_window, &mine, 1, 1, &bottom);
    Dump("mine_old_month");
    Check("mine_months_are_exact_or_say_what_they_cover", exact && drawn && Shown(L"Shown: ") &&
          Shown(L"(32-day averages)") && NothingOverlaps("mine_old_month"));
    BuildMonth(1600, 151, 180, 97);
    strcpy_s(g_store.resources[0].name, 64, "workers");
    OpenWindow(1);
    Select(3, 1, 0, 0);
    Begin();
    drawn = StatsRenderDrawStationHistory(g_window, g_window, &g_store, 1, &bottom);
    exact = drawn && Shown(L"Workers  50 waiting") && !Shown(L"Shown: ") && !Shown(L"-day averages");
    Select(3, 4, 59, 89);
    Begin();
    drawn = StatsRenderDrawStationHistory(g_window, g_window, &g_store, 1, &bottom);
    Dump("station_old_month");
    Check("station_months_are_exact_or_say_what_they_cover", exact && drawn && Shown(L"Shown: ") &&
          Shown(L"(32-day averages)") && NothingOverlaps("station_old_month"));

    // A selection made of whole bins is exactly what is shown.
    BuildMonth(200, 59, 89, 97);
    OpenWindow(5);
    long long aligned = (1984 * 365 + 40) / 4 * 4;
    Select(2, 4, (int)(aligned - 1984 * 365), (int)(aligned - 1984 * 365) + 39);
    DrawStore();
    Check("whole_bins_are_not_called_wider", Shown(L"4-day averages") && !Shown(L"Shown: ") &&
          Shown(L"Most often empty: Gravel, ") && !Shown(L"~"));
}

// --- station --------------------------------------------------------------------------------

void BusFill()
{
    memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
    memset(&g_store, 0, sizeof(g_store));
    g_store.loadState = g_store.logicalId = g_store.generation = 1;
    g_store.resourceCount = 1;
    strcpy_s(g_store.resources[0].name, 64, STATION_FLOW_NAME_FILL);
    // A real 100% plateau and a value beyond the axis from an old archive.
    const double samples[] = { 0, 50, 100, 100, 115 };
    g_store.dayCount = 5;
    for (int i = 0; i < g_store.dayCount; ++i)
    {
        StorageRenderDay& day = g_store.days[i];
        day.year = 1983; day.day = 181 + i; day.complete = 1;
        day.values[0].present = 1;
        day.values[0].quantity = samples[i];
    }
    bool inside = true, bounded = true;
    const float scales[] = { 0.75f, 1.0f, 1.5f };
    for (float dpi : scales)
    {
        SetDpi(dpi);
        OpenWindow(1);
        Away();
        Begin();
        float bottom = 600.0f;
        bool drawn = StatsRenderDrawStationHistory(g_window, g_window, &g_store, 0, &bottom);
        bounded = bounded && drawn && Shown(L"Bus fill  100% full") && Shown(L"Avg bus fill: 100%");
        const DrawnText* top = NULL;
        for (int i = 0; i < g_textCount; ++i)
            if (!wcscmp(g_texts[i].text, L"100%")) top = &g_texts[i];
        int segments = 0;
        for (int i = 0; top && i < g_lineCount; ++i)
        {
            const Line& line = g_lines[i];
            if (line.thickness != 3.25f * dpi) continue;
            ++segments;
            const float radius = line.thickness * 0.5f;
            const float low = top->y + STATION_H_GRAPH * dpi;
            inside = inside && line.y0 - radius >= top->y && line.y1 - radius >= top->y &&
                     line.y0 + radius <= low && line.y1 + radius <= low;
            if (segments == 1) inside = inside && line.y1 == (low + top->y) * 0.5f;
            if (segments == 3) inside = inside && line.y0 - radius == top->y && line.y1 == line.y0;
        }
        inside = inside && segments == 4;
    }
    Check("bus_fill_stroke_stays_inside_the_rules", inside);
    Check("bus_fill_label_matches_the_bounded_summary", bounded);
}

void Station()
{
    SetDpi(1.0f);
    memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
    memset(&g_store, 0, sizeof(g_store));
    g_store.loadState = 1; g_store.logicalId = 1; g_store.generation = 1;
    g_store.resourceCount = 2;
    strcpy_s(g_store.resources[0].name, 64, "workers");
    strcpy_s(g_store.resources[1].name, 64, STATION_FLOW_NAME_SERVED);
    for (int i = 0; i < 20; ++i)
    {
        static StorageRenderDay day;
        memset(&day, 0, sizeof(day));
        day.year = 1983; day.day = 181 + i; day.complete = 1;
        day.values[0].present = 1; day.values[0].quantity = 5.0;
        day.values[1].present = i != 9; day.values[1].quantity = 40.0;
        StorageSpanRingAdd(&g_store, &day);
        g_store.days[g_store.dayCount++] = day;
    }
    OpenWindow(1);
    ChartInteractionState* flow = FindChartInteraction(1, 1, 1, 4);
    flow->expanded = flow->defaultsApplied = 1;
    float bottom = 600.0f;
    Away();
    Begin();
    StatsRenderDrawStationHistory(g_window, g_window, &g_store, 1, &bottom);
    const float buttonX = At<float>(g_window, W_X) + At<float>(g_window, W_OFFX) + 10.0f;
    int aligned = 0;
    for (int i = 0; i < g_controlCount; ++i) if (g_controls[i].x == buttonX) ++aligned;
    Check("station_history_buttons_on_left", aligned == 2); // waiting and service; nested rows indent
    const DrawnText* waiting = Find(L"Workers  "), *served = Find(L"Net served  ");
    float x = waiting ? waiting->x + 58.0f + 464.0f * 9.0f / 19.0f : 0.0f;
    float waitingY = waiting ? waiting->y + 50.0f : 0.0f, servedY = served ? served->y + 50.0f : 0.0f;
    PointAt(x, waitingY);
    Begin();
    StatsRenderDrawStationHistory(g_window, g_window, &g_store, 1, &bottom);
    bool value = Told(L"10. July 1983: 5.0");
    if (served) x = served->x + 58.0f + 464.0f * 9.0f / 19.0f;
    PointAt(x, servedY);
    Begin();
    StatsRenderDrawStationHistory(g_window, g_window, &g_store, 1, &bottom);
    Dump("station_tooltip");
    // That day is drawn as a zero. The tooltip has to say it is not one.
    Check("station_tooltip_tells_a_drawn_zero_from_a_measured_one", value &&
          Told(L"10. July 1983: no data (shown as 0.0)"));
    Away();
}

// Test entire wrapped descriptions, not just the presence of a box. Use a centered
// window so at 1280x720 and 2x DPI both sides of the frame are off screen.
bool TooltipCopyFits(int domain, const char* key, const wchar_t* body, bool named = false)
{
    Begin();
    const float width = (float)At<int>(g_image, P_SCREEN_WIDTH), height = (float)At<int>(g_image, P_SCREEN_HEIGHT);
    const wchar_t* name = L"Electronic components";
    PointAt(width * 0.6f, height - 40.0f);
    const float scroll = TooltipBeginFrame(g_window, domain, true, NULL);
    TooltipHitTest(domain, key, name, 0.0f, 0.0f, width, height);
    if (!strcmp(key, TT_FACTORY_LIMIT))
        StatsFormat(g_ttNote, _countof(g_ttNote), STATS_TEXT_LIMIT_COUNTS, L"30", L"15", L"3", L"4", L"1", L"30");
    else
        StatsFormat(g_ttPoint, _countof(g_ttPoint), STATS_TEXT_POINT_AVERAGE,
                    L"1. September 1984", L"30. September 1984", L"12345.6 m3/day", L"29", L"30");
    TooltipEndFrame(g_window, g_dpiNow, g_font[0], 0.0f, scroll);
    wchar_t expected[640];
    swprintf_s(expected, _countof(expected), L"%ls%ls", named ? name : L"", body);
    bool fit = BoxInside(key, 0.0f, width) && BoxInside(key, FrameLeft(), FrameRight()) &&
               Told(expected) && Told(g_ttPoint[0] ? g_ttPoint : g_ttNote);
    for (int i = 0; i < g_textCount; ++i)
        if (g_texts[i].y < 0 || g_texts[i].y + g_texts[i].height > height) fit = false;
    if (!fit) printf("  %s cut off at %.0fx%.0f, %.1fx, measured %d\n", key, width, height, g_dpiNow, g_calcRectNoArg != NULL);
    return fit;
}

void TooltipLayout()
{
    bool fit = true;
    for (int shape = 0; shape < 12; ++shape)
    {
        SetDpi(1.0f + 0.5f * (shape % 3));
        Measure(shape < 6);
        OpenWindow(1);
        const int width = shape / 3 & 1 ? 1280 : 1920;
        At<float>(g_window, W_X) = width * 0.5f;
        At<int>(g_image, P_SCREEN_WIDTH) = width;
        At<int>(g_image, P_SCREEN_HEIGHT) = width * 9 / 16;
        for (const auto& item : kTooltips)
            fit = TooltipCopyFits(TT_DOMAIN_STATION, item.key, item.text) && fit;
        for (const auto& item : kStorageTooltips)
            fit = TooltipCopyFits(TT_DOMAIN_STORAGE, item.key, item.body, item.useName) && fit;
        for (const auto& item : kFactoryTooltips)
            fit = TooltipCopyFits(TT_DOMAIN_FACTORY, item.key, item.body, item.useName) && fit;
        for (const auto& item : kMineTooltips)
            fit = TooltipCopyFits(TT_DOMAIN_MINE, item.key, item.body, item.useName) && fit;
        // Localized keys resolve before the domain-specific table.
        for (const auto& item : kLocalizedTooltips)
            fit = TooltipCopyFits(TT_DOMAIN_HEAT, item.key, StatsText(item.text)) && fit;
    }
    Check("all_panel_tooltips_fit_in_full", fit);
    At<int>(g_image, P_SCREEN_HEIGHT) = 4000;
    SetDpi(1.0f);
    Measure(true);
    Away();
}

void Formatting()
{
    wchar_t text[64];
    StatsFormat(text, 64, STATS_TEXT_LIMIT_MAIN, L"100% {1} %s", L"3", L"9");
    // An argument is not read again, and nothing here is a printf format.
    bool literal = wcscmp(text, L"Bottleneck: 100% {1} %s (3 of 9 days)") == 0;
    StatsFormat(text, 8, STATS_TEXT_LIMIT_MAIN, L"x");
    Check("text_arguments_are_never_formats", literal && wcslen(text) == 7);
}
// Live details come from the real lanes. Keep their synthetic archives in the test runner's
// per-executable scratch directory, never beside the strings or a game's files.
namespace DispatchTest
{
struct Entry { void* resource; float quantity, share; };
struct Place { unsigned char building[0x1400], type[0xE98]; };
struct Stop
{
    Place place;
    unsigned char assignment[0x18], station[2 * PF_D_UNLOAD], store[PF_S_STRIDE];
    Entry entries[3];
};

void Vector(void* base, size_t offset, void* data, size_t bytes)
{
    At<void*>(base, offset) = data;
    At<void*>(base, offset + 8) = (unsigned char*)data + bytes;
}
void Init(Place& p, int type, const char* definition)
{
    strcpy_s((char*)p.type, 128, definition);
    At<int>(p.type, 0x368) = type;
    At<void*>(p.building, 0x318) = p.type;
    At<float>(p.building, 0x604) = 1.0f;
}
long long loadState = 2;
bool Settled(long long* out) { *out = loadState; return loadState != 0; }
wchar_t* GameText(void*, int id)
{
    static wchar_t name[] = L"Grocery store";
    return id == 6002 ? name : NULL;
}

void Run(const TsmHost& host, const char* scratch)
{
    static TsmHost testHost = host;
    testHost.baseDir = scratch;
    PanelFamilyConfig config = {};
    config.enabled[PANEL_FAMILY_DISTRIBUTION] = config.enabled[PANEL_FAMILY_RAIL_OFFICE] = 1;
    config.enabled[PANEL_FAMILY_SERVICES] = config.enabled[PANEL_FAMILY_POWER] = 1;
    config.buildingTypeDescOffset = 0x318; config.typeDescTypeOffset = 0x368;
    config.positionXOffset = 0x3A0; config.positionZOffset = 0x3A8; config.completionOffset = 0x604;
    config.factorOffset = 0xDDC; config.workersBeginOffset = 0xBC0; config.workersEndOffset = 0xBC8;
    config.workersNeededOffset = 0xA1C; config.consumptionRecipesOffset = 0x898;
    config.productionRecipesOffset = 0x8C8; config.recipeEntrySize = 16;
    PanelFamiliesInit(&testHost, &config);
    PanelFamilySetSettledLoad(Settled);
    static Place road, rail, school, plant;
    Init(road, PF_DISTRIBUTION, "distribution"); Init(rail, PF_RAIL_DISTRIBUTION, "rail");
    Init(school, PF_SCHOOL, "school"); Init(plant, PF_POWER_PLANT, "plant");
    static unsigned char people[2][0x100];
    people[1][PF_P_SPECIALIST] = 1;
    void* staff[] = { people[0], people[1] };
    Place* workplaces[] = { &school, &plant };
    for (Place* p : workplaces)
    {
        At<int>(p->type, 0xA1C) = 10;
        At<int>(p->type, PF_T_SPECIALISTS) = 6;
        Vector(p->building, 0xBC0, staff, sizeof(staff));
    }
    static char power[128] = "eletric";
    At<int>(power, PF_R_UNIT) = PF_R_UNIT_ELECTRIC;
    Entry output = { power, 1.0f };
    Vector(plant.type, 0x8C8, &output, sizeof(output));

    static char food[256] = "food", meat[256] = "meat", coal[256] = "coal";
    At<float>(food, PF_R_COEFFICIENT) = At<float>(meat, PF_R_COEFFICIENT) =
        At<float>(coal, PF_R_COEFFICIENT) = 1.0f;
    static Stop stops[11]; // two sources and up to nine destinations
    void* assignments[11];
    for (int i = 0; i < 11; ++i)
    {
        Stop& stop = stops[i];
        Init(stop.place, PF_SHOP, "shop_test");
        assignments[i] = stop.assignment;
        stop.assignment[PF_A_VALID] = 1;
        At<void*>(stop.assignment, PF_A_BUILDING) = stop.place.building;
        At<void*>(stop.assignment, PF_A_STATION) = stop.station;
        stop.station[(i < 2 ? 0 : PF_D_UNLOAD) + PF_D_ACTIVE] = 1;
        Vector(stop.place.building, PF_B_STORAGES, stop.store, sizeof(stop.store));
        At<float>(stop.store, PF_S_CAPACITY) = 20.0f;
        stop.entries[0] = { food, i < 2 ? 0.03f : 0.01f };
        Vector(stop.store, 0, stop.entries, sizeof(Entry));
    }
    stops[0].entries[1] = { meat, 0.0f };
    stops[0].entries[2] = { coal, 8.0f }; // wrong good
    stops[1].entries[1] = stops[1].entries[2] = { meat, PF_STOCK_NONE / 2 };
    stops[2].entries[1] = { meat, 0.0f };
    for (int i = 0; i < 3; ++i) Vector(stops[i].store, 0, stops[i].entries, (i == 2 ? 2 : 3) * sizeof(Entry));
    stops[10].entries[0] = { meat, 0.0f };
    wchar_t* title = (wchar_t*)(stops[2].place.building + 0x114);
    wcscpy_s(title, 128, L"Рынок 5%");
    wcscpy_s((wchar_t*)(stops[3].place.building + 0x114), 128, L"Building 331");
    At<int>(stops[3].place.type, T_BUILDING_NAME) = 6002;
    Vector(g_image, 0xA30AF0, stops[3].place.type, sizeof(stops[3].place.type));
    StatsRenderSetDefinitions(0xA30AF0, sizeof(stops[3].place.type), 0);
    Vector(road.building, PF_B_ASSIGNMENTS_BEGIN, assignments, 4 * sizeof(void*));
    Vector(rail.building, PF_B_ASSIGNMENTS_BEGIN, assignments, 4 * sizeof(void*));

    LaneDispatchContext context = {};
    context.contextSettled = 1; context.loadState = loadState; context.year = 1984; context.day = 1;
    strcpy_s(context.folder, sizeof(context.folder), "TestTown");
    strcpy_s(context.epoch, sizeof(context.epoch), "E1");
    auto observe = [&]() {
        PanelFamiliesBeginDispatch(&context);
        PanelFamiliesObserve(road.building, road.type, PF_DISTRIBUTION, NULL);
        PanelFamiliesObserve(rail.building, rail.type, PF_RAIL_DISTRIBUTION, NULL);
        PanelFamiliesObserve(school.building, school.type, PF_SCHOOL, NULL);
        PanelFamiliesObserve(plant.building, plant.type, PF_POWER_PLANT, NULL);
    };
    auto tick = [&]() { observe(); PanelFamiliesEndDispatch(); };
    for (int i = 0; i < 4; ++i) { tick(); PanelFamiliesReporterPump(); }
    static PanelEmptyTarget rows[10];
    int any = -1;
    const int family = PANEL_FAMILY_DISTRIBUTION;
    auto copy = [&]() { return PanelFamilyCopyEmptyTargets(family, road.building, rows, 10, &any); };
    wcscpy_s(title, 128, L"Renamed"); // hover must use the captured names
    Check("road_empty_pairs_keep_their_names", copy() == 3 && !wcscmp(rows[0].targetBuildingName, L"Рынок 5%") &&
          !wcscmp(rows[0].resourceName, L"Food") && !wcscmp(rows[1].resourceName, L"Meat") &&
          !wcscmp(rows[2].targetBuildingName, L"Grocery store"));
    Check("rail_stock_is_per_good_and_per_source", PanelFamilyCopyEmptyTargets(PANEL_FAMILY_RAIL_OFFICE,
          rail.building, rows, 10, &any) == 3 && any == 1 && !rows[0].sourcesHadStock &&
          rows[1].sourcesHadStock && !rows[2].sourcesHadStock);
    rows[1].sourcesHadStock = -1;
    Check("empty_targets_respect_the_caller", PanelFamilyCopyEmptyTargets(family, road.building, rows, 1, &any) == 1 &&
          any && rows[1].sourcesHadStock == -1 && !PanelFamilyCopyEmptyTargets(family, road.building, rows, 0, &any) &&
          !any && !PanelFamilyCopyEmptyTargets(family, rail.building, rows, 10, NULL));
    loadState = 4;
    Check("empty_targets_do_not_cross_loads", !copy() && !any);
    loadState = 2;
    stops[1].assignment[PF_A_VALID] = 0;
    observe();
    bool pending = copy() == 3 && any;
    PanelFamiliesEndDispatch();
    Check("invalid_sources_do_not_explain_empty_targets", pending && copy() == 3 && !any && !rows[1].sourcesHadStock);
    stops[1].assignment[PF_A_VALID] = 1;
    Vector(stops[1].station, PF_D_GOODS, stops[1].entries, sizeof(Entry)); // food only
    tick();
    Check("unticked_meat_is_not_an_offer", copy() == 3 && !any);
    Vector(stops[1].station, PF_D_GOODS, stops[1].entries, 0);
    Vector(stops[2].store, 0, stops[2].entries, sizeof(Entry));
    Vector(road.building, PF_B_ASSIGNMENTS_BEGIN, assignments, sizeof(assignments));
    tick();
    Check("a_ninth_pair_can_explain_the_shortage", copy() == 8 && any && !rows[7].sourcesHadStock);
    At<void*>(stops[10].station, PF_D_UNLOAD + PF_D_GOODS + 8) = (void*)1;
    tick();
    Check("a_partial_destination_list_is_not_published", !copy() && !any);
    Vector(road.building, PF_B_ASSIGNMENTS_BEGIN, assignments, 3 * sizeof(void*));
    tick();
    bool back = copy() == 1;
    observe(); PanelFamiliesAbortDispatch();
    Check("an_aborted_dispatch_clears_the_list", back && !copy() && !any);
    stops[2].entries[0].quantity = PF_STOCK_NONE;
    tick();
    Check("a_refilled_target_leaves_the_list", !copy() && !any);

    context.elapsedWeight = 1.0;
    for (context.day = 2; context.day <= 6; ++context.day)
    {
        for (Place* p : workplaces)
        {
            At<int>(p->building, 0xDEC) = context.day == 4 ? 0 : context.day == 5 ? -1 : 4;
            At<int>(p->building, 0xDF0) = context.day == 4 ? 0 : context.day == 5 ? 99 : 2;
        }
        tick();
    }
    auto crew = [](Place& p, int family, int staff, int specialists) {
        static LaneRenderBuilding view;
        if (!LaneCopyBuilding(PanelFamilyLane(family), p.building, &view)) return false;
        int checked = 0;
        for (int i = 0; i < view.history.dayCount; ++i)
        {
            const LaneDay& day = view.history.days[i];
            if (day.day < 3 || day.day > 5) continue;
            if (day.values[staff].quantity != 1 || day.values[specialists].quantity != 1 ||
                day.values[staff].capacity != (day.day == 4 ? 0 : day.day == 5 ? 10 : 4) ||
                day.values[specialists].capacity != (day.day == 4 ? 0 : day.day == 5 ? 6 : 2)) return false;
            ++checked;
        }
        return checked == 3;
    };
    Check("power_counts_open_posts", crew(plant, PANEL_FAMILY_POWER, POWER_STAFF, POWER_ENGINEERS));
    Check("services_count_open_posts", crew(school, PANEL_FAMILY_SERVICES, SERVICE_STAFF, SERVICE_SPECIALISTS));
}
} // namespace DispatchTest

} // namespace

bool FakeHeatCopy(void* building, HeatRenderBuilding* out)
{
    if (building != g_building) return false;
    *out = g_heatHistory;
    return true;
}
bool FakeWaterCopy(void* building, WaterRenderBuilding* out)
{
    if (building != g_building || !g_haveWater) return false;
    *out = g_waterHistory;
    return true;
}

int main(int argc, char** argv)
{
    if (argc < 2) return 2;
    if (argc > 2) g_language = argv[2];
    if (argc > 3 && argv[3][0]) fopen_s(&g_dump, argv[3], "wb");
    g_image = (unsigned char*)VirtualAlloc(NULL, 0xB00000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    static TsmHost host;
    host.apiVersion = TSM_API_VERSION;
    host.structSize = sizeof(host);
    host.exeBase = g_image;
    host.exeSize = 0xB00000;
    host.baseDir = argv[1];
    host.log = Log;
    host.readablePtr = Readable_;
    host.faultFilter = Filter;
    host.configString = ConfigString;
    StatsRenderInit(&host, g_image, (void*)FakePrint, (void*)DispatchTest::GameText);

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
    g_interactionEnabled = g_tooltipEnabled = g_storageCullProven = 1;
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
    g_statsRuntimeFeatures.fullChart = g_statsRuntimeFeatures.dateControls = 1;
    g_statsRuntimeFeatures.acceptedFlow = g_statsRuntimeFeatures.honestDenom = 1;
    g_statsRuntimeFeatures.stock = g_statsRuntimeFeatures.heatRender = 1;
    g_statsRuntimeFeatures.water = g_statsRuntimeFeatures.waterTooltips = 1;
    g_statsRuntimeFeatures.heatTooltips = g_statsRuntimeFeatures.storageTooltips = 1;
    g_statsRuntimeFeatures.factoryTooltips = g_statsRuntimeFeatures.stationTooltips = 1;
    g_statsRuntimeFeatures.storageCullEmpty = g_statsRuntimeFeatures.stationFlow = 1;

    TooltipLayout();
    const bool answered = PrepareFactory();
    if (!strcmp(g_language, "en")) Factory(answered);
    bool clear = answered;
    for (int shape = 0; shape < 12; ++shape)
    {
        SetDpi(1.0f + 0.5f * (shape % 3));
        Measure(shape < 6);
        const int width = shape / 3 & 1 ? 1280 : 1920;
        const auto open = [width](int type) {
            OpenWindow(type);
            At<float>(g_window, W_X) = width * 0.5f;
            At<int>(g_image, P_SCREEN_WIDTH) = width;
            At<int>(g_image, P_SCREEN_HEIGHT) = width * 9 / 16;
        };
        const auto fits = [width](const char* panel) {
            if (!g_textCount || !NothingOverlaps(panel)) return false;
            for (int i = 0; i < g_textCount; ++i)
                if (g_texts[i].x < 0 || g_texts[i].x + g_texts[i].width > width) return false;
            return true;
        };
        open(FACTORY_TYPE);
        FindChartInteraction(1, 1, 1, 1)->expanded = 1;
        Begin();
        DrawFactorySparkline(NULL, g_window);
        clear = fits("factory") && clear;
        static const int types[3] = { HEAT_PLANT_TYPE, 97, 98 };
        static const char* const names[3] = { "heat", "water", "sewage" };
        for (int i = 0; i < 3; ++i)
        {
            memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
            BuildUtilities(types[i]);
            open(types[i]);
            Away();
            FindChartInteraction(1, 1, 1, types[i] == HEAT_PLANT_TYPE ? 9 : 10)->expanded = 1;
            DrawUtility(types[i]);
            if (!shape) Dump(names[i]);
            clear = fits(names[i]) && clear;
        }
        BuildStore();
        open(5);
        DrawStore();
        if (!shape) Dump("storage");
        clear = fits("storage") && clear;
        // The longest dates there are, in the line that says what a bin covers.
        BuildMonth(3200, 59, 89, 98);
        open(5);
        Select(2, 4, 59, 89);
        DrawStore();
        clear = fits("storage_period") && Shown(L"~") && clear;
        open(98);
        Select(10, 4, 59, 89);
        DrawUtility(98);
        clear = fits("sewage_period") && clear;
        clear = clear && Shown(StatsText(STATS_TEXT_SEWAGE_HISTORY)) &&
                (g_language[0] == 'e' || !Shown(L"Sewage treatment history"));
    }
    Check("translated_panels_do_not_collide", clear);
    At<int>(g_image, P_SCREEN_HEIGHT) = 4000;
    SetDpi(1.0f);
    Measure(true);
    if (!strcmp(g_language, "en"))
    {
        Formatting();
        SharedStorage();
        Storage();
        MineSparkline();
        Months();
        BusFill();
        Station();
        Utilities();
        if (argc > 4) DispatchTest::Run(host, argv[4]);

        // Both publication buffers get reused. A stale slot must not make a
        // replaced building appear, nor override the first duplicate.
        StatsRenderFactoryRef sample[2] = {}, copy;
        sample[0].building = sample[1].building = g_building;
        sample[0].logicalId = 77;
        sample[1].logicalId = 88;
        StatsRenderPublishFactories(sample, 2);
        const bool first = FindFactory(g_building, &copy) && copy.logicalId == 77;
        StatsRenderPublishFactories(NULL, 0);
        const bool cleared = !FindFactory(g_building, &copy);
        sample[0].building = g_window;
        StatsRenderPublishFactories(sample, 1);
        Check("factory_index_follows_publication", first && cleared && !FindFactory(g_building, &copy) &&
              FindFactory(g_window, &copy) && copy.logicalId == 77);
        BuilderHooks(host);
    }
    if (g_dump) fclose(g_dump);
    printf("RESULT %s failures=%d\n", g_failures ? "fail" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
