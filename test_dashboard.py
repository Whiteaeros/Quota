# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""The window over the whole republic (stats_dashboard.cpp).

dashboard_harness.cpp runs the end of the game's frame and its input object as the 2026-11-24 build has
them, with republics made up for the purpose behind them.  As in test_wave3.py every claim is also shown
to fail when the code behind it is backed out.  What the addresses mean is checked by
verify_rvas.py, not here.

Runs on Windows (MSVC) and on Linux (zig + wine); see native_toolchain.py.
"""

import concurrent.futures
import os
import pathlib
import re
import shutil
import tempfile
import unittest

import native_toolchain


ROOT = pathlib.Path(__file__).resolve().parent
HARNESS = "dashboard_harness.cpp"
# stats_render.cpp and stats_dashboard.cpp are absent on purpose: the harness includes them.
SOURCES = (
    "stats_localization.cpp", "heat_probe.cpp", "heat_history.cpp", "heat_transaction_probe.cpp",
    "history_persistence.cpp", "history_binning.cpp", "storage_span_ring.cpp", "mine_history.cpp",
    "tsm_util.cpp", "water_history.cpp", "water_probe.cpp", "building_lane.cpp", "panel_families.cpp",
    "do_job_tickets.cpp",
)
CHECK = re.compile(r"^CHECK (\w+)=(\d)$", re.MULTILINE)
WINDOW, RENDER, LANE = "stats_dashboard.cpp", "stats_render.cpp", "building_lane.cpp"
SHIPPED_FONT = pathlib.Path(os.environ.get("STATS_ARIAL_FNT") or os.path.expanduser(
    "~/.local/share/Steam/steamapps/common/SovietRepublic/media_soviet/fontsbitmap/data/arial.fnt"))
TRANSLATED = {"the_title_covers_the_native_strip", "the_window_contents_stay_inside_the_parchment", "controls_are_centered_on_both_axes", "settings_fit_at_every_scale",
              "unloaded_vehicles_leave_the_tooltip_immediately",
              "alerts_name_the_parked_vehicles", "logistics_names_the_parked_vehicles",
              "every_tab_filters_by_type_or_severity", "it_installs_where_the_frame_ends", "the_window_stays_on_the_screen", "every_text_has_its_own_place_in_the_window",
              "figures_and_headings_are_never_cut", "every_row_has_a_box_and_it_is_on_the_screen",
              "a_small_screen_still_has_rows", "without_the_font_the_window_still_fits", "the_game_goes_on_as_it_was",
              "the_games_panel_is_left_as_it_was", "the_longest_tickets_fit_every_screen",
              "clipped_routes_are_named_without_repeating_figures"}

# On which look at the devices the window may take anything.
LIVE = "    const bool live = g_lastFrameMs && g_clock() - g_lastFrameMs <= DB_SIGHT_MS && InterfaceIsOn();\n"

# name -> (source, [(anchor, replacement)], claims that must go red)
MUTATIONS = {
    "mute_does_not_hide_alerts": (WINDOW, [("if (muted) { ++g_build->muted; return; }", "")],
        ("muting_hides_and_restores_alerts",)),
    "mute_click_jumps_camera": (WINDOW, [("ToggleMute(row->id);", "ToggleMute(row->id); JumpTo(hit->building, hit->loadState);")],
        ("mute_click_does_not_jump_camera",)),
    "mute_list_not_persisted": (WINDOW, [("    SaveMuted();", "")],
        ("mutes_persist_per_republic",)),
    "jobs_have_no_jump": (WINDOW, [("JumpTo(FindDestination(hit->destination), hit->loadState);", "break;")],
        ("jobs_go_to_the_displayed_destination",)),
    "jobs_ignore_the_plot": (WINDOW, [("x == destination.x && z == destination.z &&", "")],
        ("jobs_ignore_missing_or_demolished_destinations",)),
    "jobs_offer_an_unknown_camera": (WINDOW, [("if (hasTickets && g_inputHooked && g_config.clickToJump && g_cameraKnown)",
        "if (hasTickets && g_inputHooked && g_config.clickToJump)")], ("jobs_require_the_known_camera",)),
    "a_replacement_counts_as_the_destination": (WINDOW, [("!strcmp(live, destination.definition)", "true")],
        ("jobs_ignore_missing_or_demolished_destinations",)),
    "a_job_takes_focus_from_its_office": (WINDOW, [("case HIT_DETAIL_ROW:", "case HIT_DETAIL_ROW: g_focus = NULL;")],
        ("back_returns_to_the_office_page",)),
    "jobs_hide_the_jump_hint": (WINDOW, [("if (hasTickets && g_inputHooked", "if (false && g_inputHooked")],
        ("jobs_respect_the_jump_switch",)),
    "title_inherits_the_content_gutter": (WINDOW, [("StatsDrawFill(titleX, y, titleWidth, titleHeight, kTitle);",
        "StatsDrawFill(x, y, room, titleHeight, kTitle);")], ("the_title_covers_the_native_strip",)),
    "tall_titles_leave_a_second_strip": (WINDOW, [("u * TitleHeight(g_height / u);", "u * DB_TITLE_H;")],
        ("the_title_covers_the_native_strip",)),
    "the_cross_leaves_the_title": (WINDOW, [("const float closeY = y + (titleHeight - side) * 0.5f;", "const float closeY = y - u;")],
        ("the_title_covers_the_native_strip",)),
    "stale_building_vector_closes_jobs": (WINDOW, [("    if (!Listed(g_detail)) IndexBuildings();", "")],
        ("jobs_survive_unrelated_removals",)),
    "all_towns_sort_as_one": (WINDOW, [("const int town = wcscmp(left->town, right->town);", "const int town = 0;")],
        ("town_orders_the_list_and_empty_targets_are_live",)),
    "empty_targets_hidden": (WINDOW, [("const int n = g_targets(row->vehicleFamily, row->building, targets, PANEL_EMPTY_LIMIT, &stocked);", "const int n = 0;")],
        ("town_orders_the_list_and_empty_targets_are_live",)),
    "fill_is_not_the_full_trip_count": (WINDOW, [("const double average = Share(load);", "const double average = fullShare;")],
        ("logistics_has_the_figures_of_an_office", "logistics_has_the_figures_of_a_train_office")),
    "fill_bars_have_no_ink": (WINDOW, [("3 * u, colour);", "3 * u, kTrack);")], ("dossier_tones_and_fill_bars",)),
    "plot_drops_collected": (WINDOW, [("p.a, unit, pair);", 'p.a, unit, L\"\");')],
        ("republic_trash_plot_has_exact_date_and_values", "selected_water_plot_has_flow_and_demand")),
    "closed_water_days_are_lost": (WINDOW, [("#ifdef STATS_DAILY_WATER_HISTORY", "#if 0")],
        ("factory_consumers_show_pulses_and_missing_quality",)),
    "latin_word_split_in_cjk": (WINDOW, [("!StatsWordBreak(text[next - 1], text[next])", "text[next] && text[next] != L' ' && text[next] != L'\\n'")],
        ("cjk_wrap_preserves_embedded_words_in_both_tooltips",)),
    "language_waits_for_restart": (WINDOW, [("if (g_language >= 0) StatsSetLanguageOverride(kLanguages[g_language]);", "")],
        ("settings_save_is_surgical",)),
    "settings_are_not_persisted": (WINDOW, [("else if (!SaveSettings())", "else if (false)")], ("settings_save_is_surgical",)),
    "settings_apply_after_restart": (WINDOW, [("    g_config.alerts = g_edit.alerts;", "")], ("threshold_changes_take_effect_live",)),
    "reset_leaves_edits": (WINDOW, [("g_edit.alerts.factoryMinProductivityPct = defaults.factoryMinProductivityPct;", "")],
        ("reset_restores_the_live_defaults",)),
    "controls_align_to_the_top": (WINDOW, [("return top + (height - StatsDrawLineHeight(small)) * 0.5f;", "return top;")],
        ("controls_are_centered_on_both_axes",)),
    "controls_align_to_the_left": (WINDOW, [("width, ink, text, 1);", "width, ink, text, 0);")], ("controls_are_centered_on_both_axes",)),
    "settings_off_the_page": (WINDOW, [("DrawSettings(x, y + 3 * u, room);", "DrawSettings(x + 100 * u, y + 3 * u, room);")],
        ("settings_fit_at_every_scale",)),
    "route_names_disappear": (WINDOW, [("const bool clipped = StatsDrawTextWidth(true, text) > words;", "const bool clipped = false;")],
        ("clipped_routes_are_named_without_repeating_figures",)),
    "the_players_title_is_ignored": (WINDOW, [
        ("    if (CustomName(building, out)) return;\n", ""),
    ], ("the_players_title_is_used_by_every_source",)),
    "a_definition_is_just_its_filename": (WINDOW, [
        ("    StatsBuildingLabel(definition, friendly,", "    StatsFriendlyName(definition, friendly,"),
    ], ("no_player_title_uses_the_localized_definition",)),
    "a_construction_site_is_operating": (WINDOW, [
        ("return _finite(completion) && (!g_config.hideConstruction || completion >= 1.0f);", "return _finite(completion);"),
    ], ("construction_sites_never_appear_in_rows_totals_or_jobs",)),
    "a_readable_address_is_a_building": (WINDOW, [
        ("        if (!Listed(building)) return false;\n", ""),
    ], ("the_dashboard_skips_unlisted_and_demolished_buildings",)),
    # --- what is wrong in the republic
    "no_live_vehicle_names": (WINDOW, [
        ("PanelFamilyCopyStuckVehicles(row->vehicleFamily, row->building, vehicles, PANEL_STUCK_LIMIT)", "0"),
    ], ("alerts_name_the_parked_vehicles", "logistics_names_the_parked_vehicles",
        "unloaded_vehicles_leave_the_tooltip_immediately")),
    "nobody_is_stuck": (WINDOW, [
        ("    if (!parked || parked->quantity < t.parkedWarn) return;", "    return;"),
    ], ("stuck_vehicles_are_an_alert", "wagons_left_with_cargo_are_an_alert")),
    "waste_is_never_stuck": (WINDOW, [
        ("STATS_TEXT_DASH_ALERT_WASTE,", "STATS_TEXT_DASH_ALERT_PARKED,"),
    ], ("stuck_vehicles_are_an_alert",)),
    "every_destination_is_supplied": (WINDOW, [
        ("    if (anyGone && AtLeastPct(anyGone->quantity, stockout.warn))\n", "    if (false)\n"),
    ], ("destinations_without_goods_are_an_alert", "destinations_of_trains_without_goods_are_an_alert")),
    "trains_are_not_looked_at": (WINDOW, [
        ("!AddLane(PANEL_FAMILY_RAIL_OFFICE, AddOffice)", "false"),
    ], ("wagons_left_with_cargo_are_an_alert", "destinations_of_trains_without_goods_are_an_alert",
        "logistics_has_the_figures_of_a_train_office", "the_tickets_of_both_kinds_of_office_can_be_read")),
    "a_train_is_a_truck": (WINDOW, [
        ("    const bool trains = g_lane.type == PF_RAIL_DISTRIBUTION;\n", "    const bool trains = false;\n"),
    ], ("wagons_left_with_cargo_are_an_alert", "logistics_has_the_figures_of_a_train_office")),
    "a_wagon_is_a_vehicle": (WINDOW, [
        ("row->vehicleFamily == PANEL_FAMILY_RAIL_OFFICE ? STATS_TEXT_DASH_RAIL_HELP", "false ? STATS_TEXT_DASH_RAIL_HELP"),
    ], ("a_train_office_speaks_of_trains_and_wagons",)),
    "only_a_full_stand_overflows": (WINDOW, [
        ("const float worst = any > all ? any : all;", "const float worst = all;"),
    ], ("overflowing_containers_are_an_alert",)),
    "a_trace_of_overflow_is_an_alert": (WINDOW, [
        ("AtLeastPct(worst, trash.warn)", "AtLeastPct(worst, 1)"),
    ], ("what_is_well_is_no_alert",)),
    "fuel_is_never_low": (WINDOW, [
        ("else if (days >= 0.0 && days < runway.warn)", "else if (false)"),
    ], ("a_low_fuel_store_is_an_alert",)),
    "an_empty_store_never_burned_is_fine": (WINDOW, [
        ("    const bool none = shared >= 0.0 ? shared == 0.0 : stock < 0.00001;\n", "    const bool none = false;\n"),
    ], ("no_fuel_at_all_is_an_alert",)),
    "one_bad_day_is_a_pattern": (WINDOW, [
        ("count < t.factoryShortMinDays ||", "count < 1 ||"),
    ], ("what_is_well_is_no_alert",)),
    "no_factory_waste_limit": (RENDER, [
        ("    if (day->wasteFullPercent > 5.0f) return FACTORY_LIMIT_WASTE_FULL;\n", ""),
    ], ("waste_full_is_a_factory_alert", "waste_full_beside_the_production_rate", "factory_waste_full_line_and_tooltip")),
    "waste_limit_has_no_alert": (WINDOW, [
        ("FACTORY_LIMIT_WASTE_FULL, STATS_TEXT_DASH_ALERT_WASTE_FULL,", "FACTORY_LIMIT_WASTE_FULL, STATS_TEXT_COUNT,"),
    ], ("waste_full_is_a_factory_alert",)),
    "a_waste_problem_overrides_the_floor": (WINDOW, [
        (" || limit == FACTORY_LIMIT_WASTE_FULL)", ")"),
    ], ("waste_full_obeys_the_productivity_floor",)),
    "productivity_does_not_matter": (WINDOW, [
        ("!AtLeastPct(productivity, t.factoryMinProductivityPct)", "true"),
    ], ("productive_factories_do_not_cry_shortage",)),
    "shortages_always_use_the_old_threshold": (WINDOW, [
        ("const bool critical = AtLeastPct(share, shortage.crit);", "const bool critical = AtLeastPct(share, 75);"),
    ], ("alert_thresholds_are_configurable",)),
    "alerts_lack_explanations": (WINDOW, [
        ("    StatsFormat(g_line, 512, reason, row->cells[0], a, b, c, d, e);\n    Line(row, g_line);\n", ""),
    ], ("each_alert_explains_its_level", "a_row_tells_more_when_pointed_at")),
    "the_short_good_has_no_name": (WINDOW, [
        ("if (shortDays[slot] == count) only = only < 0 ? slot : -2;", "if (false) only = slot;"),
    ], ("a_chronic_shortage_is_an_alert",)),
    "a_shelf_is_always_full": (WINDOW, [
        ("        if (AtLeastPct(empty.quantity, shelf.warn))\n", "        if (false)\n"),
    ], ("empty_shelves_are_an_alert",)),
    "nobody_minds_a_queue": (WINDOW, [
        ("waiting.quantity >= t.queuePeople.warn", "waiting.quantity >= 500.0"),
    ], ("a_crowd_is_an_alert",)),
    "three_people_are_a_crowd": (WINDOW, [
        ("left >= people.warn;", "left >= 1.0;"),
    ], ("what_is_well_is_no_alert",)),
    "nobody_gives_up": (WINDOW, [
        ("        if (bad) Alert(", "        if (false) Alert("),
    ], ("people_who_left_the_queue_are_an_alert",)),
    "alerts_come_as_they_are_found": (WINDOW, [
        ("    float x = left->weight, y = right->weight;\n", "    float x = 0.0f, y = 0.0f;\n"),
    ], ("alerts_are_ranked_worst_first", "logistics_begins_with_what_is_stuck")),
    "a_warning_can_outrank_a_critical_one": (WINDOW, [
        ("((critical ? 2.0 : 1.0) + weight * 0.99)", "(weight * 0.99)"),
    ], ("alerts_are_ranked_worst_first",)),
    "a_row_keeps_its_advice_to_itself": (WINDOW, [
        ("    Line(row, StatsText(advice));\n", ""),
    ], ("a_row_tells_more_when_pointed_at",)),
    "a_healthy_republic_is_silent": (WINDOW, [
        ("g_tab == DASHBOARD_TAB_ALERTS ? STATS_TEXT_DASH_HEALTHY : STATS_TEXT_DASH_NOTHING", "STATS_TEXT_DASH_NOTHING"),
    ], ("a_healthy_republic_has_no_alerts",)),
    # --- the figures
    "three_shares_are_two": (WINDOW, [
        ("c(100 - fullPercent - partPercent, 0);", "c(partPercent, 0);"),
    ], ("logistics_has_the_figures_of_an_office",)),
    "a_rate_is_left_out": (WINDOW, [
        ("            factor += day->factor;\n", ""),
    ], ("production_has_output_rate_and_bottleneck",)),
    "the_trash_of_the_last_stand": (WINDOW, [
        ("        g_build->generated += made;\n", "        g_build->generated = made;\n"),
    ], ("the_trash_of_the_republic_is_the_sum_of_its_stands",)),
    "a_stand_nobody_measured_counts": (WINDOW, [
        ("    if (days)\n    {\n        made /= days;\n        taken /= days;\n        g_build->generated",
         "    if (true)\n    {\n        made /= days ? days : 1;\n        taken /= days ? days : 1;\n        g_build->generated"),
    ], ("a_stand_without_a_whole_day_is_not_in_the_sum",)),
    "no_stand_overflows": (WINDOW, [
        ("    if (overflows) ++g_build->overflowing;\n", ""),
    ], ("overflowing_stands_are_counted",)),
    "recent_is_forever": (WINDOW, [
        ("    return ordinal <= today && ordinal >= today - DB_RECENT_DAYS;", "    return ordinal <= today;"),
    ], ("days_long_past_are_not_recent",)),
    "a_factory_never_changes": (WINDOW, [
        ("                   out->generation == factory->generation ? 1 : 0;", "                   true ? 1 : 0;"),
    ], ("days_before_a_rebuild_are_not_of_the_factory",)),
    "a_factory_keeps_its_first_week": (WINDOW, [
        ("        if (slot->count == DB_FACTORY_DAYS)\n", "        if (slot->count == DB_FACTORY_DAYS) { InterlockedIncrement(&slot->sequence); return; }\n        if (false)\n"),
    ], ("a_factory_keeps_its_last_week",)),
    "only_64_factories_have_days": (WINDOW, [
        ("#define DB_FACTORIES        STATS_RENDER_FACTORY_CAPACITY", "#define DB_FACTORIES        64"),
    ], ("every_factory_has_its_days",)),
    "a_lane_gives_its_oldest_days": (LANE, [
        ("memcpy(out->days, history->days + (count - out->dayCount), ", "memcpy(out->days, history->days + 0 * (count - out->dayCount), "),
    ], ("what_counts_is_the_newest_day",)),
    "a_week_cannot_cover_a_month": (WINDOW, [
        ("#define DB_FACTORY_DAYS     30", "#define DB_FACTORY_DAYS     7"),
    ], ("a_producer_shows_three_periods", "republic_totals_use_closed_calendar_days")),
    "rates_are_not_quantities": (WINDOW, [
        ("            sum[i] += amount * workdays;", "            sum[i] += amount;"),
    ], ("utilities_use_measured_workdays",)),
    "the_silo_is_the_harvest": (WINDOW, [
        ("volume.Add(b.year, b.day, gain > 0.0 ? gain : 0.0);", "volume.Add(b.year, b.day, b.values[FARM_STORE].quantity);"),
    ], ("crops_are_gains_not_stocks",)),
    "tabs_ignore_parchment": (WINDOW, [
        ("room / (float)DASHBOARD_TABS, left = x +", "g_width / (float)DASHBOARD_TABS, left = g_x +"),
    ], ("the_window_contents_stay_inside_the_parchment",)),
    "trash_banner_on_all_civic_chips": (WINDOW, [
        ("if (Civic(STATS_TEXT_DASH_TYPE_STAND) && table->loadState)", "if (g_tab == DASHBOARD_TAB_CIVIC && table->loadState)"),
    ], ("civic_trash_banner_only_on_trash",)),
    "station_fill_as_a_fraction": (WINDOW, [
        ("day->busFillPct / 100.0", "day->busFillPct"),
    ], ("station_metrics_have_distinct_columns",)),
    "production_issue_flush_left": (WINDOW, [
        ("else if (layout->columns[column].title == STATS_TEXT_DASH_COL_LIMIT)", "else if (false)"),
    ], ("production_centers_issue_and_fuel",)),
    "filter_has_no_effect": (WINDOW, [
        ("        if (type != kFilters[g_tab][g_filter[g_tab]].type) return NULL;", ""),
    ], ("every_tab_filters_by_type_or_severity",)),
    "filter_keeps_the_old_page": (WINDOW, [
        ("        g_filter[g_tab] = hit->value;\n        g_page = 0;", "        g_filter[g_tab] = hit->value;"),
    ], ("chips_keep_sort_but_reset_page",)),
    # --- whose figures they are
    "an_unsettled_republic_is_shown": (WINDOW, [
        ("    if (now.loadState != g_context.loadState) Forget();\n", ""),
    ], ("nothing_is_shown_while_no_republic_is_settled", "a_click_on_the_republic_before_goes_nowhere",
        "the_jobs_of_the_republic_before_are_closed")),
    "a_click_comes_before_the_question": (WINDOW, [
        ("    if (g_open) Settle();\n", ""),
        ("    Refresh();\n    DrawWindow();\n", "    Settle();\n    Refresh();\n    DrawWindow();\n"),
        ("    if (!g_config.context(&now) || !now.loadState || now.loadState != loadState) return;\n", ""),
    ], ("a_click_on_the_republic_before_goes_nowhere", "a_jobs_click_cannot_cross_a_load")),
    "a_load_is_only_a_busy_moment": (WINDOW, [
        ("now.loadState != g_context.loadState) return BUILD_CHANGED;", "now.loadState != g_context.loadState) return BUILD_BUSY;"),
    ], ("a_load_while_the_list_is_made_empties_it", "the_jobs_of_the_republic_before_are_closed")),
    "a_busy_moment_is_a_load": (WINDOW, [
        ("        else if (built == BUILD_CHANGED)\n", "        else\n"),
    ], ("a_load_while_the_list_is_made_empties_it", "a_list_being_written_is_read_on_the_next_frame")),
    "the_jobs_outlive_their_republic": (WINDOW, [
        ("    g_detail = g_focus = NULL;\n    g_focusPending = g_clicked = g_escape = false;\n", "    g_focusPending = g_clicked = g_escape = false;\n"),
    ], ("the_jobs_of_the_republic_before_are_closed",)),
    "the_camera_asks_nobody": (WINDOW, [
        ("    if (!g_config.context(&now) || !now.loadState || now.loadState != loadState) return;\n", ""),
    ], ("the_camera_asks_whose_building_it_is",)),
    "a_mark_is_overlooked": (WINDOW, [
        (" ||\n        *((unsigned char*)building + PF_B_DEMOLISHED)) return false;", ") return false;"),
    ], ("nobody_goes_to_what_is_being_pulled_down", "jobs_ignore_missing_or_demolished_destinations")),
    "old_heat_and_old_stops_are_shown": (WINDOW, [
        ("if (plant.loadState != g_context.loadState || plant.dayCount < 0 || plant.dayCount > HEAT_HISTORY_RENDER_DAYS) continue;", ""),
    ], ("nothing_of_the_republic_before_is_shown",)),
    "old_stations_are_shown": (WINDOW, [
        ("        if (found != 1 || station.loadState != g_context.loadState) continue;\n", "        if (found != 1) continue;\n"),
    ], ("nothing_of_the_republic_before_is_shown",)),
    "old_factories_are_shown": (WINDOW, [
        ("if (factory.loadState != g_context.loadState || factory.outputCount < 1", "if (factory.outputCount < 1"),
    ], ("nothing_of_the_republic_before_is_shown",)),
    "a_factory_of_another_republic_has_the_same_number": (WINDOW, [
        ("        if (slot->logicalId != factory->logicalId || slot->loadState != factory->loadState) continue;\n",
         "        if (slot->logicalId != factory->logicalId) continue;\n"),
        ("            return out->logicalId == factory->logicalId && out->loadState == factory->loadState &&\n", "            return\n"),
    ], ("a_factory_has_the_days_of_its_own_republic",)),
    "half_a_list_is_a_list": (WINDOW, [
        ("        const int found = HeatHistoryCopyBuildingAt(index, &plant, g_tab == DASHBOARD_TAB_ALERTS ? DB_RECENT_DAYS + 1 : DB_FACTORY_DAYS);\n        if (found < 0) return false;\n",
         "        const int found = HeatHistoryCopyBuildingAt(index, &plant, g_tab == DASHBOARD_TAB_ALERTS ? DB_RECENT_DAYS + 1 : DB_FACTORY_DAYS);\n        if (found < 0) break;\n"),
        ("        const int found = WaterHistoryCopyBuildingAt(index, &plant, DB_FACTORY_DAYS);\n        if (found < 0) return false;\n",
         "        const int found = WaterHistoryCopyBuildingAt(index, &plant, DB_FACTORY_DAYS);\n        if (found < 0) break;\n"),
        ("        const int found = MineHistoryCopyBuildingAt(index, &mine, DB_FACTORY_DAYS);\n        if (found < 0) return false;\n",
         "        const int found = MineHistoryCopyBuildingAt(index, &mine, DB_FACTORY_DAYS);\n        if (found < 0) break;\n"),
        ("        const int found = StationHistoryCopyRecent(index, &station);\n        if (found < 0) return false;\n",
         "        const int found = StationHistoryCopyRecent(index, &station);\n        if (found < 0) break;\n"),
    ], ("a_list_being_written_is_read_on_the_next_frame",)),
    "all_days_for_every_alert": (WINDOW, [("LANE_RECENT_DAYS : DB_RECENT_DAYS + 1;", "LANE_RECENT_DAYS : LANE_RECENT_DAYS;")],
        ("alerts_copy_only_the_latest_week",)),
    "unfiltered_snapshots": (WINDOW, [("return alerts || filter.label", "return true || filter.label")],
        ("filtered_build_skips_unrelated_families",)),
    "worker_slider_ignored": (WINDOW, [("&inputs, g_config.alerts.workerMissingWarnPct);", "&inputs, 25);")],
        ("worker_alert_uses_strict_manual_target_share",)),
    "a_list_is_made_on_every_frame": (WINDOW, [
        ("#define DB_REFRESH_MS       1500", "#define DB_REFRESH_MS       0"),
    ], ("lists_refresh_after_1500_ms_while_open",)),
    "a_closed_window_goes_on_reading": (WINDOW, [
        ("    if (!g_open || !StatsDrawBegin(&g_surface)) { g_drawn = false; return; }\n",
         "    if (!g_open) { Settle(); Refresh(); g_builtAt = 0; return; }\n    if (!StatsDrawBegin(&g_surface)) return;\n"),
    ], ("a_closed_window_does_nothing",)),
    # --- the mouse and the keys
    "clicks_go_through": (WINDOW, [
        ("            button[0] = button[1] = 0;\n", ""),
        ("        taken[0] = taken[1] = 0;\n", ""),
    ], ("a_click_on_the_window_is_not_the_games", "the_window_takes_clicks_to_its_edges")),
    "a_closed_window_still_takes_clicks": (WINDOW, [
        ("    const bool visible = live && g_sight.there && !g_asked.toggle;", "    const bool visible = live;"),
    ], ("a_closed_window_takes_no_clicks",)),
    "a_button_is_the_games_again_off_the_window": (WINDOW, [
        ("        g_buttons[i].ours = g_buttons[i].held = taken[0] != 0;\n", "        g_buttons[i].ours = false;\n        g_buttons[i].held = taken[0] != 0;\n"),
    ], ("a_button_taken_stays_taken_until_it_is_let_go",)),
    "a_drag_is_cut_off_at_the_window": (WINDOW, [
        ("        if (down && over)\n", "        if (held && over)\n"),
    ], ("a_drag_begun_elsewhere_goes_on",)),
    "every_click_is_ours": (WINDOW, [
        ("    const bool over = visible && _finite(cursor[0]) && _finite(cursor[1]) &&\n"
         "                      Inside(cursor[0], cursor[1], g_sight.x, g_sight.y, g_sight.width, g_sight.height);\n",
         "    const bool over = visible;\n"),
    ], ("a_click_beside_the_window_is_the_games", "the_window_takes_clicks_to_its_edges")),
    "the_wheel_zooms_as_well": (WINDOW, [
        ("        *wheel = 0.0f;\n", ""),
    ], ("a_click_on_the_window_is_not_the_games",)),
    "the_menu_has_a_window_too": (WINDOW, [
        (LIVE, "    const bool live = true;\n"),
    ], ("without_the_republic_on_the_screen_the_input_is_the_games", "a_press_out_of_sight_is_the_games")),
    "a_window_is_there_long_after_its_last_frame": (WINDOW, [
        ("#define DB_SIGHT_MS         250", "#define DB_SIGHT_MS         1000"),
    ], ("a_press_out_of_sight_is_the_games", "what_was_pressed_too_long_ago_is_dropped")),
    "the_frame_takes_what_nobody_dropped": (WINDOW, [
        ("    if (g_lastFrameMs && now - g_lastFrameMs > DB_SIGHT_MS) OutOfSight();", "    if (false) OutOfSight();"),
    ], ("what_was_pressed_too_long_ago_is_dropped",)),
    # As it was when the key did nothing in the game: these two are why.
    "only_the_thread_that_draws_may_read": (WINDOW, [
        ("    if (input != g_exeBase + DB_INPUT) return;\n",
         "    if (input != g_exeBase + DB_INPUT || !g_drawThread || GetCurrentThreadId() != g_drawThread) return;\n"),
    ], ("the_key_opens_and_closes", "the_key_works_however_often_the_devices_are_read",
        "clicks_work_however_often_the_devices_are_read", "the_title_drags_however_often_the_devices_are_read",
        "the_log_says_once_that_the_input_arrives", "a_click_on_the_window_is_not_the_games")),
    "a_frame_is_good_for_one_look": (WINDOW, [
        (LIVE, "    static ULONGLONG seen;\n    const bool live = g_lastFrameMs != seen && InterfaceIsOn();\n    seen = g_lastFrameMs;\n"),
    ], ("the_key_works_however_often_the_devices_are_read", "clicks_work_however_often_the_devices_are_read",
        "the_title_drags_however_often_the_devices_are_read")),
    "two_presses_are_one": (WINDOW, [
        ("        g_asked.toggle = !g_asked.toggle;\n", "        g_asked.toggle = true;\n"),
    ], ("two_threads_at_once_lose_nothing",)),
    "every_look_is_logged": (WINDOW, [
        ("    if (first) g_inputTold = true;\n", ""),
    ], ("the_log_says_once_that_the_input_arrives",)),
    "a_fault_keeps_the_lock": (WINDOW, [
        ("        __finally { ReleaseSRWLockExclusive(&g_handover); }\n",
         "        __finally { if (!AbnormalTermination()) ReleaseSRWLockExclusive(&g_handover); }\n"),
    ], ("nobody_waits_forever",)),
    "nobody_asks_whether_the_interface_is_on": (WINDOW, [
        (" <= DB_SIGHT_MS && InterfaceIsOn();", " <= DB_SIGHT_MS;"),
    ], ("a_press_out_of_sight_is_the_games",)),
    "what_was_pressed_is_kept_for_later": (WINDOW, [
        ("    if (!live) OutOfSight();\n", ""),
    ], ("nothing_pressed_before_happens_when_it_comes_back",)),
    "out_of_sight_everything_is_let_go": (WINDOW, [
        ("    if (!live) OutOfSight();\n", "    if (!live) { OutOfSight(); memset(g_buttons, 0, sizeof(g_buttons)); g_escapeOurs = false; }\n"),
    ], ("a_button_taken_in_sight_stays_quiet_out_of_it",)),
    "any_input_object_will_do": (WINDOW, [
        ("    if (input != g_exeBase + DB_INPUT) return;\n", ""),
    ], ("without_the_republic_on_the_screen_the_input_is_the_games",)),
    "the_game_talks_over_the_window": (WINDOW, [
        ("        *(wchar_t*)(g_exeBase + DB_GAME + DB_G_HOVER_TEXT) = 0;\n", ""),
    ], ("the_game_says_nothing_at_the_cursor_over_the_window",)),
    "ctrl_makes_no_difference": (WINDOW, [
        ("pressed[g_hotkeyCode] && HotkeyFree(input))", "pressed[g_hotkeyCode])"),
    ], ("with_ctrl_the_key_is_the_games",)),
    "escape_opens_the_menu_as_well": (WINDOW, [
        ("        input[DB_KEY_ESCAPE] = input[DB_I_PRESSED + DB_KEY_ESCAPE] = 0;\n", ""),
        ("        input[DB_KEY_ESCAPE] = pressed[DB_KEY_ESCAPE] = 0;\n", ""),
    ], ("escape_closes_the_window_and_nothing_else",)),
    "escape_is_taken_for_one_frame": (WINDOW, [
        ("        g_escapeOurs = input[DB_KEY_ESCAPE] != 0;\n", "        g_escapeOurs = false;\n"),
    ], ("escape_closes_the_window_and_nothing_else",)),
    # --- the window
    "pages_never_end": (WINDOW, [
        ("    if (g_page >= g_pages) g_page = g_pages - 1;\n", ""),
    ], ("the_wheel_turns_the_pages",)),
    "a_page_is_kept_for_the_next_tab": (WINDOW, [
        ("        if (g_tab != hit->value) { g_tab = hit->value; g_dirty = true; }\n        g_page = 0;\n",
         "        if (g_tab != hit->value) { g_tab = hit->value; g_dirty = true; }\n"),
    ], ("another_tab_begins_at_its_first_page",)),
    "headings_are_only_words": (WINDOW, [
        ("    g_orderColumn = g_sortColumn[table->tab];\n", "    g_orderColumn = -1;\n"),
    ], ("a_heading_sorts_the_list",)),
    "the_cross_is_an_ornament": (WINDOW, [("    case HIT_CLOSE: Close(); break;\n", "    case HIT_CLOSE: break;\n")],
        ("the_cross_closes_the_window",)),
    "the_window_leaves_on_the_right": (WINDOW, [
        ("    if (g_x > g_surface.width - margin - g_width) g_x = g_surface.width - margin - g_width;\n", ""),
    ], ("the_window_stays_on_the_screen",)),
    "the_window_leaves_at_the_top": (WINDOW, [("    if (g_y < margin) g_y = margin;\n", "")], ("the_window_stays_on_the_screen",)),
    "the_window_is_always_as_large": (WINDOW, [
        ("g_width = floorf(u * (DB_WIDTH < across ? DB_WIDTH : across));", "g_width = floorf(u * DB_WIDTH);"),
    ], ("the_window_stays_on_the_screen",)),
    "a_small_screen_has_twelve_rows": (WINDOW, [
        ("    int rows = (int)((down - around) / DB_ROW_H);\n", "    int rows = 40;\n"),
    ], ("the_window_stays_on_the_screen",)),
    "texts_are_as_long_as_they_are": (WINDOW, [("    if (width > room)\n    {\n        int length", "    if (false)\n    {\n        int length")],
        ("every_text_has_its_own_place_in_the_window",)),
    "all_letters_are_average_width": (RENDER, [
        ("units += StatsFontBounds::Advance(*text, text[1]);", "units += 32;"),
    ], ("alerts_name_the_parked_vehicles", "logistics_names_the_parked_vehicles")),
    "columns_are_half_as_wide": (WINDOW, [
        ("const float grow = wide && !towns ? 1.2f : 1.0f,", "const float grow = 0.7f,"),
    ], ("figures_and_headings_are_never_cut",)),
    "a_box_may_leave_the_screen": (WINDOW, [
        ("    if (x + width > g_surface.width - margin) x = g_surface.width - margin - width;\n", ""),
    ], ("every_row_has_a_box_and_it_is_on_the_screen",)),
    "the_window_cannot_be_taken_by_its_title": (WINDOW, [
        ("        if (g_left.valid) { g_x = g_left.x - g_dragX;", "        if (false) { g_x = g_left.x - g_dragX;"),
    ], ("the_title_drags_the_window",)),
    "a_drag_moves_only_while_held_at_draw_time": (WINDOW, [
        ("        if (g_left.valid) { g_x = g_left.x - g_dragX; g_y = g_left.y - g_dragY; }",
         "        if (g_leftHeld && g_cursor) { g_x = g_cursorX - g_dragX; g_y = g_cursorY - g_dragY; }"),
    ], ("two_threads_drag_and_drop_at_the_sampled_position", "a_quick_drag_beside_the_cross_moves_the_window")),
    "the_render_thread_reads_the_cursor_again": (WINDOW, [
        ("    if (!g_cursor) g_cursor = StatsCursor(&g_cursorX, &g_cursorY);",
         "    g_cursor = StatsCursor(&g_cursorX, &g_cursorY);"),
    ], ("two_threads_drag_and_drop_at_the_sampled_position",)),
    "the_title_stops_short_of_the_edge": (WINDOW, [
        ("    AddHit(titleX, y, titleWidth, titleHeight, HIT_TITLE);",
         "    AddHit(titleX, y, titleWidth - u * DB_TITLE_H, titleHeight, HIT_TITLE);"),
    ], ("a_quick_drag_beside_the_cross_moves_the_window",)),
    "the_pointer_goes_under_the_text": (WINDOW, [
        ("    StatsDrawBarrier();\n    // Whole pixels,", "    // Whole pixels,"),
    ], ("the_pointer_is_above_the_window_and_its_box",)),
    "the_window_forgets_its_place": (WINDOW, [
        ("    g_open = true;\n    g_drawn = false;\n", "    g_open = true;\n    g_drawn = g_placed = false;\n"),
    ], ("it_opens_where_it_was_left",)),
    # --- to a building
    "the_camera_looks_past_the_building": (WINDOW, [
        ("        from[i] = target[i] - front[i] * distance;\n", "        from[i] = target[i];\n"),
    ], ("a_click_on_a_row_goes_to_the_building",)),
    "the_camera_lies_on_the_ground": (WINDOW, [("    if (front[1] > -0.25f)\n", "    if (front[1] >= 0.0f && false)\n")],
        ("it_looks_down_on_a_building",)),
    "a_building_is_taken_on_trust": (WINDOW, [("    if (i == bytes / sizeof(void*) || !StatsSampleRange(position,", "    if (!StatsSampleRange(position,")],
        ("what_was_pulled_down_is_not_looked_into",)),
    "the_jump_has_no_switch": (WINDOW, [("    if (!g_config.clickToJump || !g_cameraKnown ||", "    if (!g_cameraKnown ||")],
        ("the_jump_can_be_switched_off",)),
    "a_building_is_not_looked_for": (WINDOW, [
        ("if (table->rows[table->order[i]].building == g_focus) { g_page = i / rows; break; }", "if (false) break;"),
    ], ("it_opens_with_the_row_of_a_building_in_sight",)),
    "a_panel_opens_only_the_list": (WINDOW, [
        ("    if (g_drillDown && g_tab == DASHBOARD_TAB_LOGISTICS) g_detail = building;", "    if (false) g_detail = building;"),
    ], ("a_panel_can_open_the_jobs_of_its_building",)),
    "tickets_are_copied_for_every_line": (RENDER, [
        ("    if (line <= 0 || !count || office.officeBuilding != building)\n", "    if (true)\n"),
    ], ("the_tickets_of_both_kinds_of_office_can_be_read",)),
    "the_page_is_of_the_office_before": (RENDER, [
        ("    if (line <= 0 || !count || office.officeBuilding != building)\n", "    if (!count)\n"),
    ], ("the_tickets_of_both_kinds_of_office_can_be_read",)),
    "old_routes_are_mixed_in": (RENDER, [
        ("    if (recent != DoJobTicketIsRecent(b, todayOrdinal)) return recent;\n", ""),
    ], ("the_tickets_of_both_kinds_of_office_can_be_read",)),
    "tickets_have_one_row_however_narrow": (WINDOW, [
        ("room < u * DB_ONE_ROW && rows > 1 ? 2 : 1", "false ? 2 : 1"),
    ], ("the_longest_tickets_fit_every_screen",)),
    "the_route_runs_into_the_figures": (WINDOW, [
        ("tickets && each == 1 ? room - metrics - 8 * u : room;", "room;"),
    ], ("the_longest_tickets_fit_every_screen",)),
    "the_first_ticket_is_asked_for_twice": (WINDOW, [
        ("        if (line) g_drillDown(", "        if (true) g_drillDown("),
    ], ("a_page_of_tickets_is_of_one_copy",)),
    "a_ticket_names_only_the_latest_source": (RENDER, [
        ("    if (job->sourceCount <= 1)", "    if (true)"),
    ], ("uncut_tickets_explain_the_trip",)),
    "only_a_cut_route_is_told": (WINDOW, [
        ("            *told = whole;", "            if (clipped) *told = whole;"),
    ], ("uncut_tickets_explain_the_trip",)),
    "no_jobs_is_an_empty_page": (WINDOW, [("    if (count < 0) return false;\n", "    if (count < 0) return true;\n")],
        ("a_building_without_jobs_shows_the_list", "a_list_that_ended_leads_back")),
    # --- what goes wrong
    "a_fault_is_forgotten": (WINDOW, [
        ("    if (InterlockedExchange(&g_state, -1) == -1) return;\n", ""),
    ], ("a_fault_closes_the_window_for_good",)),
    "after_a_fault_the_mouse_is_kept": (WINDOW, [
        ("    if (!Running()) return false;\n", ""),
        (LIVE, "    const bool live = true;\n"),
    ], ("after_a_fault_every_click_is_the_games",)),
    "a_fault_lets_go_of_the_button": (WINDOW, [
        ("    KeepTaken(input); // first", "    if (!Running()) return false;\n    KeepTaken(input); // first"),
    ], ("a_button_held_through_a_fault_is_never_a_click",)),
    "the_mouse_is_asked_before_what_is_held": (WINDOW, [
        ("    KeepTaken(input); // first", "    float early[3];\n    if (g_sight.there) g_getMouseSolid(input, early);\n    KeepTaken(input); // first"),
    ], ("a_button_held_through_a_fault_is_never_a_click",)),
    "a_batch_is_always_open": (WINDOW, [
        ("    if (batch) (*(t_EndDraw*)", "    (*(t_EndDraw*)"),
    ], ("a_batch_a_fault_left_closed_is_not_closed_again", "the_game_goes_on_as_it_was")),
    "every_build_is_the_known_one": (WINDOW, [("    if (!MATCHES(DB_FRAME_CHECK, kFrameEnd) || site + 6", "    if (site + 6")],
        ("another_build_gets_no_window",)),
    "every_engine_is_the_known_one": (WINDOW, [("|| !InputIsKnown() ||", "||")], ("without_the_mouse_the_key_walks_the_tabs",)),
    "every_camera_is_the_known_one": (WINDOW, [("    return MATCHES(DB_CAMERA_CHECK, kCameraMove) &&\n", "    return\n")],
        ("without_the_camera_nothing_moves",)),
    "off_is_nearly_off": (WINDOW, [("    if (!Dash::g_host || !g_config.enabled || !g_config.context)\n", "    if (!Dash::g_host || !g_config.context)\n")],
        ("switched_off_it_touches_nothing",)),
    "the_frame_does_not_end": (WINDOW, [("    if (batch) (*(t_EndDraw*)(g_exeBase + DB_ENDDRAW_IAT))(panel2d);\n", "    (void)panel2d;\n")],
        ("the_game_goes_on_as_it_was",)),
    "the_panel_is_left_as_it_is": (WINDOW, [("        StatsDrawRestore(&state);\n", "")], ("the_games_panel_is_left_as_it_was",)),
    "a_windows_clipping_stays": (RENDER, [
        ("    g_panelSetClipping(g_exeBase + P_PANEL2D, 0.0f, (float)*(int*)(g_exeBase + P_SCREEN_HEIGHT), 0.0f, 0.0f);\n", ""),
    ], ("the_games_panel_is_left_as_it_was",)),
    "the_window_goes_under_the_texts": (RENDER, [
        ("    g_drawBatchOpen = false;\n    g_panelEndDraw(g_exeBase + P_PANEL2D);\n    g_printAllTexts(g_exeBase + P_FONTMANAGER, g_basicTechnique);\n",
         "    g_drawBatchOpen = false;\n    g_panelEndDraw(g_exeBase + P_PANEL2D);\n"),
    ], ("the_game_goes_on_as_it_was",)),
}


class Dashboard(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._directory = tempfile.TemporaryDirectory(prefix="dashboard-", ignore_cleanup_errors=True)
        cls.addClassCleanup(cls._directory.cleanup)
        cls.workspace = pathlib.Path(cls._directory.name)
        cls.toolchain = native_toolchain.find(cls.workspace)
        if cls.toolchain is None:
            raise unittest.SkipTest("needs MSVC on Windows, or zig and wine on Linux")
        cls.addClassCleanup(cls.toolchain.close)
        cls.workers = max(1, min(8, (os.cpu_count() or 2) - 1))
        (cls.workspace / "host" / "plugins").mkdir(parents=True)
        shutil.copyfile(ROOT / "stats_strings.ini", cls.workspace / "host" / "plugins" / "stats_strings.ini")
        shutil.copytree(ROOT / "lang", cls.workspace / "host" / "plugins" / "lang")
        cls.font = SHIPPED_FONT.is_file()
        if cls.font:
            shutil.copyfile(SHIPPED_FONT, cls.workspace / "host" / "arial.fnt")
        (cls.workspace / "objects").mkdir()
        with concurrent.futures.ThreadPoolExecutor(cls.workers) as pool:
            list(pool.map(lambda source: cls.toolchain.compile(
                ROOT / source, cls.object(source), ROOT), (HARNESS, *SOURCES)))

    @classmethod
    def object(cls, source):
        return cls.workspace / "objects" / (pathlib.Path(source).stem + cls.toolchain.object_suffix)

    def run_harness(self, name, replacements, language):
        directory = self.workspace / name
        (directory / "archives").mkdir(parents=True, exist_ok=True)
        executable = directory / "dashboard_harness.exe"
        self.toolchain.link([replacements.get(source, self.object(source)) for source in (HARNESS, *SOURCES)], executable)
        completed = self.toolchain.run(executable, self.workspace / "host", language, directory / "archives")
        self.assertIn(f"FONT {'shipped' if self.font else 'bounds'}", completed.stdout)
        return completed, {key: int(value) for key, value in CHECK.findall(completed.stdout)}

    def mutate(self, name):
        source, edits, _ = MUTATIONS[name]
        directory = self.workspace / f"{name}-src"
        directory.mkdir()
        text = (ROOT / source).read_text(encoding="utf-8")
        for anchor, replacement in edits:
            self.assertEqual(1, text.count(anchor),
                             f"{name}: the anchor no longer matches exactly once in {source}; "
                             f"re-anchor the mutation rather than dropping it\n{anchor}")
            text = text.replace(anchor, replacement)
        compiled = source
        if source in (WINDOW, RENDER):
            shutil.copyfile(ROOT / HARNESS, directory / HARNESS)
            compiled = HARNESS
        (directory / source).write_text(text, encoding="utf-8", newline="\n")
        output = directory / self.object(compiled).name
        self.toolchain.compile(directory / compiled, output, ROOT)
        return {compiled: output}

    def test_every_claim_holds(self):
        # Workshop layout: the INI sits beside the loaded module, not in host.pluginDir.
        ini = self.workspace / "fixed" / "stats.ini"
        ini.parent.mkdir()
        ini.touch()
        completed, checks = self.run_harness("fixed", {}, "en")
        detail = f"\n{completed.stdout}\n{completed.stderr}"
        named = {claim for _, _, claims in MUTATIONS.values() for claim in claims}
        self.assertLessEqual(named, set(checks), f"the harness no longer reports a claim{detail}")
        self.assertEqual([], sorted(name for name, value in checks.items() if not value), detail)
        self.assertEqual(0, completed.returncode, detail)
        self.assertIn(b"language = ru\r\n", ini.read_bytes())

    def test_the_translated_window_fits(self):
        for lang in ("ru", "pl", "de", "zh_cn"):
            with self.subTest(language=lang):
                completed, checks = self.run_harness(f"translated-{lang}", {}, lang)
                detail = f"\n{completed.stdout}\n{completed.stderr}"
                self.assertEqual(TRANSLATED, set(checks), detail)
                self.assertEqual([], sorted(name for name, value in checks.items() if not value), detail)
                self.assertEqual(0, completed.returncode, detail)

    def test_each_part_backed_out_turns_its_claims_red(self):
        def attempt(name):
            return self.run_harness(name, self.mutate(name), "en")

        with concurrent.futures.ThreadPoolExecutor(self.workers) as pool:
            pending = {name: pool.submit(attempt, name) for name in MUTATIONS}
        for name, future in pending.items():
            with self.subTest(mutation=name):
                completed, checks = future.result()
                detail = f"\n{completed.stdout}\n{completed.stderr}"
                self.assertNotEqual(0, completed.returncode, detail)
                for claim in MUTATIONS[name][2]:
                    self.assertEqual(0, checks.get(claim), f"{claim} still passes with the code backed out{detail}")


class Wiring(unittest.TestCase):
    """What the harness cannot see: that the plugin itself uses the parts it tests."""

    @classmethod
    def setUpClass(cls):
        cls.stats = (ROOT / "stats.cpp").read_text(encoding="utf-8")
        cls.window = (ROOT / WINDOW).read_text(encoding="utf-8")
        cls.collector = (ROOT / "m1_collector.h").read_text(encoding="utf-8")

    def test_the_two_files_a_player_edits(self):
        for name in ("stats.ini", "stats_strings.ini"):
            data = (ROOT / name).read_bytes()
            self.assertFalse(data.startswith(b"\xef\xbb\xbf"), name)
            self.assertEqual(data.count(b"\n"), data.count(b"\r\n"), name)
            self.assertNotIn(b"\r\r", data, name)
        capacity = int(re.search(r"#define STATS_TABLE_CAPACITY (\d+)", (ROOT / "stats_localization.cpp").read_text(encoding="utf-8"))[1])
        self.assertLess((ROOT / "stats_strings.ini").stat().st_size, capacity // 2)

    def test_the_settings_are_read_and_documented(self):
        ini = (ROOT / "stats.ini").read_text(encoding="utf-8")
        features, section = re.split(r"(?m)^\[dashboard\]$", re.split(r"(?m)^\[features\]$", ini)[1])
        self.assertEqual(1, len(re.findall(r"(?m)^dashboard = 1$", features)))
        self.assertIn('ConfigDword("features", "dashboard", 1)', self.stats)
        for key, value, fallback in (("hotkey_vk", "0x77", "VK_F8"), ("max_rows", "12", "12"),
                                     ("default_tab", "0", "DASHBOARD_TAB_ALERTS"), ("click_to_jump", "1", "1")):
            self.assertEqual(1, len(re.findall(rf"(?m)^{key} = {value}$", section)), key)
            self.assertIn(f'ConfigDword("dashboard", "{key}", {fallback})', self.stats)

    def test_alert_settings_reach_the_dashboard(self):
        section = (ROOT / "stats.ini").read_text(encoding="utf-8").split("\n[dashboard]\n")[1]
        defaults = {"factory_min_productivity_pct": 80, "worker_missing_warn_pct": 25, "factory_short_min_days": 2,
                    "parked_warn_count": "0.05", "parked_crit_count": "1.00", "parked_crit_pct": 25}
        for prefix, unit, warn, crit in (
            ("factory_short", "pct", 40, 75), ("fuel_runway", "days", 5, 2),
            ("trash_full", "pct", 20, 50), ("shop_empty", "pct", 15, 50),
            ("station_gave_up", "pct", 15, 40), ("do_stockout", "pct", 15, 50),
            ("station_gave_up", "people", 5, 20), ("queue", "people", 5, 10),
            ("queue", "capacity_pct", 50, 150),
        ):
            defaults[f"{prefix}_warn_{unit}"] = warn
            defaults[f"{prefix}_crit_{unit}"] = crit
        self.assertIn("LoadDashboardThresholds(dashboardConfig.alerts);", self.stats)
        reader = self.stats.split("static void LoadDashboardThresholds(")[1].split("\n}")[0]
        for key, value in defaults.items():
            self.assertEqual(1, section.splitlines().count(f"{key} = {value}"), key)
            self.assertIn(f'"{key}"', reader)

    def test_every_word_has_both_languages_and_the_same_places_for_figures(self):
        table = {}
        for line in (ROOT / "stats_strings.ini").read_text(encoding="utf-8").splitlines():
            if line.startswith("["):
                section = table.setdefault(line.strip("[]"), {})
            elif line.startswith("dash_"):
                key, value = line.split(" = ", 1)
                section[key] = value
        self.assertEqual(list(table["en"]), list(table["ru"]))
        header = (ROOT / "stats_localization.h").read_text(encoding="utf-8")
        for key, english in table["en"].items():
            self.assertEqual(sorted(re.findall(r"\{\d\}", english)), sorted(re.findall(r"\{\d\}", table["ru"][key])), key)
            name = f"STATS_TEXT_{key.upper()}"
            self.assertIn(f"    {name},\n", header)
            tab = key.startswith("dash_tab_")  # these are one after the other, and only the first is named
            self.assertTrue(tab or re.search(rf"\b{name}\b", self.window), f"{key} is never shown")

    def test_the_tickets_are_what_a_row_leads_to(self):
        self.assertIn("DashboardSetDrillDown(g_statsRuntimeFeatures.doJobTickets ? StatsJobTicketLine : NULL);", self.stats)
        init = self.stats[self.stats.index("int TsmPluginInit("):]
        self.assertLess(init.index("DoJobTicketsInit(host"), init.index("DashboardSetDrillDown("))
        render = (ROOT / RENDER).read_text(encoding="utf-8")
        line = render[render.index("int StatsJobTicketLine("):]
        self.assertIn("    static DoJobTicketSnapshot office;", line[:line.index("\n}\n")])  # 20 KB are not for the stack
        self.assertEqual(1, render.count("DashboardOpenForBuilding(panel->building, DASHBOARD_TAB_LOGISTICS);"))

    def test_the_simulation_thread_does_nothing_for_it(self):
        # The only word to it from the collector is the reporter's, where the closed rows are written out.
        self.assertEqual(1, self.collector.count("DashboardNoteFactoryDay("))
        drain = self.collector[self.collector.index("static void M1DrainRows(void)"):]
        self.assertIn("DashboardNoteFactoryDay(", drain[:drain.index("\n}\n")])
        dispatch = self.stats[self.stats.index("static void ObserveBuildings("):self.stats.index("static void FinishElectricityCalibrationDispatch")]
        self.assertNotIn("Dashboard", dispatch)
        for source in ("building_lane.cpp", "panel_families.cpp", "heat_history.cpp", "water_history.cpp", "mine_history.cpp",
                       "station_history.cpp", "storage_history.cpp"):
            self.assertNotIn("Dashboard", (ROOT / source).read_text(encoding="utf-8"), source)

    def test_live_providers_are_registered_before_install(self):
        setup = self.stats[self.stats.index("DashboardInit(host,"):self.stats.index("DashboardInstall();")]
        for call in ("DashboardSetTownLookup(StatsBuildingTown)",
                     "DashboardSetEmptyTargets(PanelFamilyCopyEmptyTargets)",
                     "DashboardSetWaterConsumers(FactoryCopyWaterConsumers, nullptr)"):
            self.assertEqual(setup.count(call), 1, call)

    def test_it_is_installed_after_everything_else(self):
        start = self.stats[self.stats.index("int TsmPluginStart(void)"):]
        self.assertEqual(1, start.count("DashboardInstall();"))
        for other in ("StatsRenderInstall();", "StorageRenderInstall()", "StationRenderInstall()", "MineRenderInstall()"):
            self.assertLess(start.index(other), start.index("DashboardInstall();"))

    def test_no_memory_is_taken_while_it_draws(self):
        self.assertEqual([], re.findall(r"\b(?:new|malloc|realloc|HeapAlloc)\b", re.sub(r"//.*", "", self.window)))
        self.assertEqual(3, self.window.count("calloc("))  # the two tables once, and one slot a factory


if __name__ == "__main__":
    unittest.main()
