// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Included by wave3_harness inside its synthetic game environment.
void Wave9WaterTest()
{
    const StatsRuntimeFeatures saved = g_statsRuntimeFeatures;
    g_statsRuntimeFeatures.factoryTooltips = 1;
    g_statsRuntimeFeatures.fullChart = g_statsRuntimeFeatures.stock = 1;
    OpenWindow(FACTORY_TYPE);
    StatsRenderFactoryRef mill = {};
    mill.building = g_building;
    mill.loadState = 712; mill.logicalId = 12; mill.generation = 1;
    mill.outputCount = 1; mill.primaryOutputKey = mill.outputs[0].resourceKey = 43;
    strcpy_s(mill.outputs[0].name, 64, "steel");
    mill.inputCount = 2;
    strcpy_s(mill.inputs[0].name, 64, "water"); mill.inputs[0].unitKind = STATS_UNIT_VOLUME;
    strcpy_s(mill.inputs[1].name, 64, "coal"); mill.inputs[1].unitKind = STATS_UNIT_MASS;
    StatsRenderResetHistory(mill.loadState);
    StatsRenderPublishFactories(&mill, 1);
    auto draw = [](float x, float y) { PointAt(x, y); Begin(); DrawFactorySparkline(NULL, g_window); };
    ChartInteractionState* state = FindChartInteraction(mill.loadState, mill.logicalId, mill.generation, 1);
    state->expanded = 1;
    StatsRenderDailyFrame days[3] = {};
    StatsRenderDailyFrame& day = days[0];
    day.year = 1984; day.outputCount = 1; day.outputs[0].quantity = 2.0f;
    day.stockInputCount = 1; day.stockInputs[0].descriptorSlot = 1; day.stockInputs[0].quantity = 5.0f;
    StatsRenderPublishFrame(&mill, &day);
    draw(-1, -1);
    Check("no_water_graph_without_observations", Shown(L"Detailed chart") && !Shown(L"Water supply"));
    StatsRenderHistoryRequest request = {};
    StatsRenderTakeHistoryRequest(&request); // superseded by the next two live days
    days[1] = day;
    days[1].day = 2; days[1].waterDays = days[1].qualityDays = 1;
    days[1].waterLowFlowPercent = 26.75f; days[1].waterQualityPercent = 97.125f;
    StatsRenderPublishFrame(&mill, &days[1]);
    days[2] = days[1];
    days[2].day = 10; days[2].waterLowFlowPercent = 100.0f; days[2].qualityDays = 0;
    StatsRenderPublishFrame(&mill, &days[2]);
    draw(-1, -1);
    Check("live_water_in_details", Shown(L"Modeled primary output") && Shown(L"Water supply"));
    state->expanded = 0;
    draw(-1, -1);
    Check("compact_factory_has_no_water", !Shown(L"Water supply") && !Shown(L"Water quality") &&
          At<float>(g_window, W_BOTTOM) == 645.0f);
    const int start = 1984 * 365;
    const bool archived = StatsRenderTakeHistoryRequest(&request) &&
        StatsRenderReplaceHistory(&request, start, start + 10, days, 3) == STATS_HISTORY_REPLACE_APPLIED;
    g_clickX = 1195 + 10; g_clickY = 630;
    draw(-1, -1);
    g_clickX = g_clickY = -1;
    Check("water_replaces_empty_stock_lane", archived && state->expanded && Shown(L"Water supply") &&
          Shown(L"Coal  5.00 t") && !Shown(L"Water - no data in selected period"));
    // Mode 2: base x=1195. Two 252px charts, 18px gutter. 20% across is Jan 3.
    const float left = 1195.0f + 30.0f;
    const DrawnText* title = Find(L"Water supply");
    const float y = title ? title->y : 0;
    draw(left + 50, y + 42);
    const bool supply = Told(L"3. January 1984: 73.25 %");
    draw(left + 270 + 50, y + 42);
    Check("factory_water_hover_by_date", supply && Told(L"3. January 1984: 97.125 %"));
    draw(left + 270 + 252, y + 42);
    Check("dry_tank_is_not_zero_quality", Told(L"11. January 1984: no full day data"));
    draw(left + 50, y + 5);
    Check("water_label_is_descriptive", g_ttHave && !Told(L"January") && Told(L"demand"));
    bool fits = true;
    const float scales[] = { 0.75f, 1.0f, 1.5f, 2.0f };
    for (float dpi : scales)
    {
        SetDpi(dpi);
        OpenWindow(FACTORY_TYPE);
        draw(-1, -1);
        fits &= InsideTheFrame("factory-water") && Shown(L"Water supply") && Shown(L"Water quality");
    }
    Check("factory_water_fits_mode_two", fits);
    SetDpi(1.0f);
    OpenWindow(FACTORY_TYPE);
    state->datePreset = 4;
    state->customStartOrdinal = state->customEndOrdinal = start + 2;
    draw(-1, -1);
    Check("water_uses_the_selected_dates", Shown(L"Water supply  73.") && Shown(L"Water quality  97.1%"));
    StatsRenderPublishFactories(NULL, 0);
    StatsRenderResetHistory(0);
    g_statsRuntimeFeatures = saved;
}
