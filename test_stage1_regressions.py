# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""The eight Stage 1 bug fixes and their review, driven through the real plugin sources.

stage1_regression_harness.cpp holds the scenarios and prints one CHECK line per claim.
This file asserts that every claim holds, and then backs the fixes out one at a time, in a
copy, and asserts that the claims which name that bug go red.  A regression test that has
never failed proves nothing, and most of these bugs were invisible: a chart missing its
older sessions looks like a chart.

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
HARNESS = "stage1_regression_harness.cpp"
# stats.cpp is absent on purpose: the harness includes it.
SOURCES = (
    "stats_render.cpp", "stats_localization.cpp", "electricity_probe.cpp",
    "electricity_calibration.cpp", "history_persistence.cpp", "history_binning.cpp",
    "storage_history.cpp", "storage_span_ring.cpp", "storage_render.cpp",
    "station_history.cpp", "station_render.cpp", "vehicle_registry_probe.cpp",
    "mine_probe.cpp", "heat_probe.cpp", "heat_transaction_probe.cpp", "heat_history.cpp",
    "mine_history.cpp", "mine_render.cpp", "station_served_flow.cpp", "tsm_util.cpp",
    "water_history.cpp", "water_probe.cpp", "building_lane.cpp",
    "panel_families.cpp", "do_job_tickets.cpp", "stats_dashboard.cpp",
)
# Reached only through the harness translation unit.
HARNESS_CHAIN = (HARNESS, "stats.cpp", "m1_collector.h", "save_context_trace.h")

CHECK = re.compile(r"^CHECK (\w+)=(\d)$", re.MULTILINE)

# name -> (harness group, source, [(anchor, replacement)], claims that must go red)
MUTATIONS = {
    "wave9_0_manual_crew_prevents_false_shortage": ("diagnostics", "stats.cpp", [
        ("sample->workersNeeded = StatsEffectiveCrew(building, sample->workersNeeded);", "(void)0;"),
    ], ("manual_crew_prevents_false_shortage",)),
    "wave9_1_factory_live_water_survives_pause": ("diagnostics", "stats.cpp", [
        ("const float ratio = a / volume;", "const float ratio = 1.0f;"),
    ], ("factory_live_water_survives_pause",)),
    "wave9_2_tank_must_cover_demand_at_quality": ("diagnostics", "stats.cpp", [
        ("enough = volume >= demand;", "enough = true;"),
    ], ("tank_must_cover_demand_at_quality",)),
    "wave9_3_factory_skips_nonconsumer_and_invalid_tanks": ("diagnostics", "stats.cpp", [
        ("*(const int*)(store + PF_S_KIND) != PF_S_KIND_WATER", "false"),
    ], ("factory_skips_nonconsumer_and_invalid_tanks",)),
    "wave9_4_factory_water_survives_reload": ("diagnostics", "m1_collector.h", [
        ("frame.waterDays = waterLow >= 0.0;", "frame.waterDays = 0;"),
    ], ("factory_water_survives_reload",)),
    "wave9_5_legacy_days_do_not_dilute_water": ("diagnostics", "m1_collector.h", [
        ("frame->waterQualityPercent, frame->qualityDays, -1.0f", "frame->waterQualityPercent, frame->observedDays, -1.0f"),
    ], ("legacy_days_do_not_dilute_water",)),
    "wave9_6_factory_live_water_survives_pause": ("diagnostics", "stats_render.cpp", [
        ("if (row.building && row.loadState == load) out[n++] = row;", "if (false) out[n++] = row;"),
    ], ("factory_live_water_survives_pause",)),
    "bug1_replay_newest_first": ("sessions", "history_persistence.cpp", [
        ("            reader->fileIndex += reader->replaying ? -1 : 1;\n",
         "            ++reader->fileIndex;\n"),
        ("    reader->fileIndex = reader->fileCount - 1;\n", "    reader->fileIndex = 0;\n"),
    ], ("multi_session_storage", "multi_session_station", "multi_session_mine",
        "multi_session_heat")),
    "bug2_order_by_file_time": ("sessions", "history_persistence.cpp", [
        ("    int stamp = strcmp(left->stamp, right->stamp);\n", "    int stamp = 0;\n"),
        ("    if (left->fileTimeProven && right->fileTimeProven && left->fileTime != right->fileTime)\n",
         "    if (left->fileTime != right->fileTime)\n"),
    ], ("multi_session_storage", "multi_session_station", "multi_session_mine",
        "multi_session_heat", "source_order_factory_ignores_file_times")),
    "bug1_blank_line_ends_the_file": ("sessions", "history_persistence.cpp", [
        ("            if (reader->lineLength) return 1;\n            continue;\n",
         "            return reader->lineLength ? 1 : -1;\n"),
    ], ("bad_line_costs_only_itself",)),
    "bug3_storage_tracked_past_the_cap_lost": ("caps", "storage_history.cpp", [
        ("        (g_dispatchCount >= STORAGE_MAX_BUILDINGS && !FindIdentity(&local, false, NULL)))\n",
         "        g_dispatchCount >= STORAGE_MAX_BUILDINGS)\n"),
    ], ("over_cap_storage_keeps_every_tracked",)),
    "bug3_storage_slots_never_reclaimed": ("caps", "storage_history.cpp", [
        ("        freeSlot = ReclaimableIdentity();\n", "        freeSlot = NULL;\n"),
    ], ("demolished_storage_give_up_their_slots", "demolition_churn_never_exhausts_slots")),
    "bug3_station_slots_never_reclaimed": ("caps", "station_history.cpp", [
        ("        freeSlot = ReclaimableIdentity();\n", "        freeSlot = NULL;\n"),
    ], ("demolished_station_give_up_their_slots",)),
    "bug3_retired_ids_stay_in_the_table": ("caps", "history_persistence.cpp", [
        ("    if (!target && replacedLogicalId > 0)\n", "    if (false)\n"),
    ], ("reclaimed_storage_survive_a_reload", "reclaimed_station_survive_a_reload",
        "reclaimed_mine_survive_a_reload")),
    "bug4_missing_record_is_idle": ("frame", "heat_history.cpp", [
        ("        return accepted->frameIncomplete ? HEAT_MISSING_NOT_CAPTURED : HEAT_MISSING_NO_RECORD;\n",
         "        return HEAT_MISSING_NO_RECORD;\n"),
    ], ("heat_overflow_tick_is_a_gap_not_idle",)),
    "bug4_factory_total_from_part_of_a_day": ("frame", "m1_collector.h", [
        ("    if (!sample->transactionComplete)\n", "    if (false)\n"),
    ], ("factory_overflow_day_has_no_accepted_total",)),
    "bug4_overflow_not_flagged": ("frame", "stats.cpp", [
        ("        g_transactionFrame.incomplete = 1;\n"
         "        InterlockedIncrement64(&g_transactionOverflows);\n",
         "        InterlockedIncrement64(&g_transactionOverflows);\n"),
    ], ("tx_overflow_is_flagged", "heat_overflow_tick_is_a_gap_not_idle")),
    "bug5_previous_build_water_slots": ("water", "stats.cpp", [
        ("begin + (size_t)kNativeWaterSlot * g_resourceStride", "begin + (size_t)44 * g_resourceStride"),
        ("begin + (size_t)kNativeUsageWaterSlot * g_resourceStride",
         "begin + (size_t)45 * g_resourceStride"),
    ], ("water_resolves_at_48_and_49",)),
    "bug6_no_context_without_a_load": ("republic", "stats.cpp", [
        ("    FollowRepublic(snapshot, begin);\n", ""),
    ], ("new_republic_gets_a_context", "new_republic_records_before_its_first_save",
        "first_save_inherits_the_unsaved_days_once", "second_new_republic_has_its_own_history")),
    "bug6_unseen_load_taken_for_new": ("republic", "save_context_trace.h", [
        ("    return watch->fromSave ? WORLD_UNRECOGNISED : WORLD_NEEDS_CONTEXT;\n",
         "    return WORLD_NEEDS_CONTEXT;\n"),
    ], ("unconfirmed_load_is_not_a_new_republic",)),
    "bug7_boardings_not_deducted": ("flow", "station_history.cpp", [
        ("        identity->flowTickBoarded += served;\n", ""),
    ], ("boarding_is_served_not_gave_up", "two_buses_and_an_arrival_balance",
        "boarding_and_giving_up_together_split")),
    "bug7_late_boarding_not_matched": ("flow", "station_history.cpp", [
        ("CancelUnmatched(identity->flowUnmatchedLoss, slot, walkOn);\n",
         "CancelUnmatched(identity->flowUnmatchedLoss, slot, 0) + walkOn;\n"),
    ], ("boarding_seen_a_tick_late_is_not_gave_up", "boarding_across_midnight_is_not_gave_up")),
    "bug8_ids_reused_after_corruption": ("tables", "history_persistence.cpp", [
        ("    *nextLogicalId = maximum + 1;\n", "    *nextLogicalId = 1;\n"),
        ("        *nextLogicalId = row->logicalId + 1;\n        behind = true;\n",
         "        behind = true;\n"),
    ], ("corrupt_table_storage_isolates_history", "truncated_table_storage_isolates_history",
        "missing_table_storage_isolates_history")),
    "bug8_older_row_overwrites_generation": ("tables", "history_persistence.cpp", [
        ("        if (row->generation <= target->generation) return false;\n",
         "        if (row->generation == target->generation) return false;\n"),
    ], ("late_storage_row_keeps_the_new_generation", "late_station_row_keeps_the_new_generation")),
    "bug8_locked_table_replaced": ("tables", "history_persistence.cpp", [
        ("    if (state == HISTORY_SIDECAR_UNREADABLE ||\n", "    if (\n"),
    ], ("locked_table_is_waited_for_not_replaced",)),
    "bug8_failed_save_forgotten": ("tables", "storage_history.cpp", [
        ("    if (SaveSidecar()) g_reporter.sidecarDirty = 0;\n",
         "    if (SaveSidecar() || (g_reporter.sidecarDirty = 0)) g_reporter.sidecarDirty = 0;\n"),
    ], ("failed_table_save_is_retried",)),
    "bug8_partial_factory_table_committed": ("tables", "m1_collector.h", [
        ("    if (!valid || !complete || declaredNext <= maximum) return M1_IDENTITIES_CORRUPT;\n", ""),
    ], ("factory_table_damage_commits_nothing",)),
    # --- what the review of Stage 1 reproduced ---
    "b1_only_the_calendar_tells_republics_apart": ("worlds", "save_context_trace.h", [
        ("    if (!most && !(standing && consecutive)) return WORLD_MATCH_OTHER;\n",
         "    if (!most && !consecutive) return WORLD_MATCH_OTHER;\n"),
    ], ("same_day_republic_is_a_new_one", "next_day_republic_is_a_new_one")),
    "b1_saves_link_to_the_last_world_dispatched": ("worlds", "save_context_trace.h", [
        ("            MatchWorld(&g_world, ordinal, begin, count) != WORLD_MATCH_SAME) *ahead = 1;\n",
         "            false) *ahead = 1;\n"),
    ], ("early_saves_follow_the_republic_they_came_from",)),
    "b1_saves_without_a_history_are_dropped": ("worlds", "save_context_trace.h", [
        ("        else StageSaveLocked(g_saveWriteCandidateFolder, g_saveWriteCandidateAhead);\n", ""),
    ], ("early_saves_follow_the_republic_they_came_from",
        "date_and_buildings_may_change_on_different_ticks",
        "an_abandoned_republics_slot_shows_no_other_history")),
    "b1_a_glitch_closes_the_history": ("worlds", "save_context_trace.h", [
        ("    if (watch->detached && watch->leftCount && ordinal >= watch->leftOrdinal &&\n",
         "    if (false &&\n"),
    ], ("a_republic_that_comes_back_was_never_left",)),
    "b2_context_published_before_the_save_is_linked": ("worlds", "stats.cpp", [
        ("    PumpSaveAssociations();\n    M1ReporterPump();\n",
         "    M1ReporterPump();\n    PumpSaveAssociations();\n"),
    ], ("loading_a_save_just_written_reads_its_own_table",)),
    "b2_context_does_not_wait_for_the_link": ("worlds", "m1_collector.h", [
        ("        !SaveAssociationPending(folder) &&\n", ""),
        ("        else if (!SaveAssociationPending(folder)) // saved again while the table was read\n",
         "        else\n"),
    ], ("a_load_waits_for_its_link",)),
    "b3_valid_table_trusted_over_newer_rows": ("tables", "m1_collector.h", [
        ("    if (behind) context->nextLogicalId = maximum + 1;\n",
         "    if (behind && table != M1_IDENTITIES_VALID) context->nextLogicalId = maximum + 1;\n"),
    ], ("a_stale_factory_table_reissues_no_id",)),
    "b3_ids_guessed_when_the_archive_is_locked": ("tables", "m1_collector.h", [
        ("        return M1IdentitiesUnavailable(folder, \"has a session file that cannot be read\");\n",
         "        maximum = 99999;\n"),
    ], ("an_unreadable_archive_issues_no_factory_id",)),
    "b3_ids_restart_when_the_lineage_is_unresolved": ("tables", "m1_collector.h", [
        ("        return M1IdentitiesUnavailable(folder, \"has a lineage that does not resolve\");\n",
         "        return true;\n"),
    ], ("an_unresolved_lineage_issues_no_factory_id",)),
    "b3_corrupt_table_replaced_where_it_lies": ("tables", "m1_collector.h", [
        ("        return M1IdentitiesUnavailable(folder, \"is corrupt and cannot be set aside\");\n",
         "        {}\n"),
    ], ("a_table_that_cannot_be_set_aside_is_not_replaced",)),
    "i1_tracked_buildings_look_stale_after_a_reload": ("caps", "storage_history.cpp", [
        ("(identity->lifecycle != 2 && identity->missedScans < STORAGE_IDENTITY_STALE_TICKS))\n",
         "(identity->lifecycle != 2 && g_dispatch.observationTick - identity->lastSeenTick <\n"
         "             STORAGE_IDENTITY_STALE_TICKS))\n"),
    ], ("reload_at_the_cap_keeps_every_storage",)),
    "i2_rejected_rows_date_a_session": ("damage", "history_persistence.cpp", [
        ("                                           &row) ||\n        !HistoryOrdinal(",
         "                                           &row))\n"
         "        return strstr(line, \"\\\"y\\\":9999\") && HistoryOrdinal(9999, 1, ordinal);\n"
         "    if (!HistoryOrdinal("),
    ], ("a_rejected_row_does_not_date_its_session",)),
    "i2_only_the_last_block_is_searched": ("damage", "history_persistence.cpp", [
        ("                              &key->lastOrdinal, &lastOwn) || !offset) break;\n",
         "                              &key->lastOrdinal, &lastOwn) || true) break;\n"),
    ], ("a_long_damaged_tail_does_not_hide_the_last_day",)),
    "i2_file_times_never_used": ("damage", "history_persistence.cpp", [
        ("i < sessions; ++i) keys[order[i]].fileTimeProven = 1;\n",
         "i < sessions; ++i) keys[order[i]].fileTimeProven = 0;\n"),
    ], ("proven_file_times_order_sessions",)),
    "i2_file_times_always_believed": ("damage", "history_persistence.cpp", [
        ("        else usable = false;\n        previousEnd = end;\n", "        previousEnd = end;\n"),
    ], ("unproven_file_times_do_not_order_sessions",)),
    "i3_heat_stops_after_a_bad_row": ("damage", "heat_history.cpp", [
        ("    int missingCause = ClassifyMissingTransaction(g_hookInstalled, accepted);\n    bool idleZero",
         "    if (!g_archiveHealthy) return;\n"
         "    int missingCause = ClassifyMissingTransaction(g_hookInstalled, accepted);\n    bool idleZero"),
    ], ("heat_survives_torn_rows",)),
    "i3_health_outlives_its_context": ("damage", "mine_history.cpp", [
        ("    InterlockedExchange(&g_archiveHealthy, 1); // of this context, not of the last one\n", ""),
    ], ("mine_health_belongs_to_the_context",)),
    "i3_ids_restart_without_a_table": ("damage", "history_persistence.cpp", [
        ("    *nextLogicalId = maximum + 1;\n", "    *nextLogicalId = 1;\n"),
        ("        *nextLogicalId = row->logicalId + 1;\n        behind = true;\n",
         "        behind = true;\n"),
    ], ("mine_survives_corrupt_table", "mine_survives_missing_table", "heat_survives_corrupt_table",
        "heat_survives_missing_table")),
    "i4_window_ends_a_tick_early": ("flow", "station_history.cpp", [
        ("    int slot = identity->flowSettleSlot;\n    int boarded",
         "    int slot = identity->flowSettleSlot;\n"
         "    identity->flowAccum[STATION_FLOW_GAVEUP] += identity->flowUnmatchedLoss[slot];\n"
         "    identity->flowUnmatchedLoss[slot] = 0;\n    int boarded"),
    ], ("boarding_on_the_last_tick_of_the_window",)),
    "i4_midnight_moves_people_to_the_next_day": ("flow", "station_history.cpp", [
        ("    if (unsettled)\n", "    if (false)\n"),
    ], ("gave_up_before_midnight_stays_there", "arrival_before_midnight_stays_there")),
    "i4_departures_not_credited": ("flow", "station_served_flow.cpp", [
        ("    else CreditLoadChange(e, load, onboard, onboardCount);\n}\n",
         "    else StationHistoryBoardingsUnknown(e->station, INT_MAX);\n}\n"),
    ], ("boarding_on_departure_is_served",)),
    "i4_exchanges_counted_net": ("flow", "station_served_flow.cpp", [
        ("        e->onboardSteady = 1;\n", "        e->onboardSteady = 0;\n"),
    ], ("full_exchange_is_seen",)),
    "i4_any_list_change_is_an_exchange": ("flow", "station_served_flow.cpp", [
        ("    else if (e->onboardSteady && onboardCount >= 0", "    else if (onboardCount >= 0"),
    ], ("rebuilt_lists_are_not_exchanges",)),
    "i4_an_unseen_boarding_excuses_everybody": ("flow", "station_served_flow.cpp", [
        ("            StationHistoryBoardingsUnknown(target, load); // first sight",
         "            StationHistoryBoardingsUnknown(target, INT_MAX); // first sight"),
    ], ("an_unseen_boarding_excuses_no_more_than_it_can_hold",)),
    "freight_single_counts_as_vanished": ("flow", "station_served_flow.cpp", [
        ("        if (idx >= 0) g_track[idx].seenTick = tick;\n", ""),
        ("        bool credited = idx >= 0 && g_track[idx].lastTick == tick;",
         "        if (idx >= 0) g_track[idx].seenTick = tick;\n"
         "        bool credited = idx >= 0 && g_track[idx].lastTick == tick;"),
    ], ("a_freight_single_after_detaching_has_not_vanished",)),
    "missed_detach_between_refreshes": ("flow", "station_served_flow.cpp", [
        ("ReportVanishedVehicles(tick, refresh, begin, count)", "ReportVanishedVehicles(tick, true, begin, count)"),
    ], ("detaching_between_refreshes_keeps_the_engine",)),
    "i4_unreadable_vehicles_ignored": ("flow", "station_served_flow.cpp", [
        ("    return everyVehicleRead;\n", "    return true;\n"),
        ("    if (!ReportVanishedVehicles(tick, refresh, begin, count)) return false;\n", ""),
    ], ("an_unreadable_vehicle_is_not_giving_up", "a_vanished_vehicle_is_not_giving_up")),
    "i5_footer_read_up_to_the_first_surprise": ("tables", "m1_collector.h", [
        ("    return !checked && strcmp(line, exact) == 0;\n",
         "    int read = 0;\n    return sscanf_s(line, \"END\\t%d\", &read) == 1 && read == count;\n"),
    ], ("a_factory_table_is_read_whole_or_not_at_all",)),
    "i5_generations_have_no_bound": ("tables", "history_persistence.cpp", [
        ("        row->generation >= HISTORY_PERSISTENCE_MAX_GENERATION ||\n", ""),
    ], ("a_generation_with_no_successor_is_refused",)),
    "i6_a_record_known_to_be_short_is_summed": ("frame", "m1_collector.h", [
        ("    if (!sample->transactionComplete)\n", "    if (sample->transactionNotCaptured)\n"),
    ], ("factory_unreadable_day_has_no_accepted_total",
        "factory_resource_limit_day_has_no_accepted_total")),
    "i6_ticks_of_an_unreadable_factory_are_skipped": ("frame", "m1_collector.h", [
        ("        InterlockedIncrement(&g_m1InvalidSamples);\n        M1AcceptedGap(sample->building);\n",
         "        InterlockedIncrement(&g_m1InvalidSamples);\n"),
    ], ("factory_invalid_factory_day_has_no_accepted_total",
        "factory_unreadable_first_day_has_no_accepted_total")),
    "i6_another_threads_transactions_are_ignored": ("frame", "stats.cpp", [
        ("        InterlockedExchange(&g_transactionForeign, 1);\n", ""),
    ], ("factory_foreign_thread_day_has_no_accepted_total",)),
    "i6_dispatches_without_a_walk_are_skipped": ("worlds", "stats.cpp", [
        ("        M1AcceptedGapAll(snapshot->year, snapshot->dayOfYear);\n", "        {}\n"),
    ], ("a_dispatch_nothing_was_sampled_in_leaves_no_accepted_total",)),
    "i7_only_the_first_64_factories_open": ("worlds", "stats.cpp", [
        ("g_renderFactoryCount >= STATS_RENDER_FACTORY_CAPACITY)", "g_renderFactoryCount >= 64)"),
    ], ("every_factory_can_be_opened",)),
    "i7_failed_promotions_pile_up": ("worlds", "history_persistence.cpp", [
        ("    HistoryPersistenceRemoveDirectory(directory);\n    RemoveDirectoryA(folderPath);\n", ""),
    ], ("a_failed_promotion_leaves_nothing_behind",)),
    # --- what the review of round 2 reproduced ---
    "r3_queued_factory_rows_follow_the_slot": ("slots", "m1_collector.h", [
        ("    if (HistoryPersistenceSlotAsOf(\"factory\", folder, loadState, resolved, capacity))\n",
         "    if (false)\n"),
    ], ("Main_slot_opens_with_the_new_republics_table", "Main_slot_shows_no_old_factory_days",
        "Main_slot_leaves_the_old_rows_where_they_were", "Named_slot_shows_no_old_factory_days")),
    "r3_queued_rows_follow_the_slot": ("slots", "history_persistence.cpp", [
        ("    if (HistoryPersistenceSlotAsOf(lane->kind, folder, lane->loadState, resolved, capacity))\n",
         "    if (false)\n"),
    ], tuple(f"reused_{lane}_slot_leaves_the_old_rows_where_they_were"
             for lane in ("storage", "station", "mine", "heat")) +
       ("reused_mine_slot_shows_no_old_days", "reused_heat_slot_shows_no_old_days")),
    "r3_storage_keeps_the_old_buildings": ("slots", "storage_history.cpp", [
        ("        if (_stricmp(g_identityFolder, seed.folder) != 0)\n", "        if (false)\n"),
    ], ("reused_storage_slot_has_only_the_new_buildings",)),
    "r3_station_keeps_the_old_buildings": ("slots", "station_history.cpp", [
        ("        if (_stricmp(g_identityFolder, seed.folder) != 0)\n", "        if (false)\n"),
    ], ("reused_station_slot_has_only_the_new_buildings",)),
    "r3_a_demolished_town_is_another_republic": ("slots", "save_context_trace.h", [
        ("    if (!most && !(standing && consecutive)) return WORLD_MATCH_OTHER;\n",
         "    if (!most) return WORLD_MATCH_OTHER;\n"),
    ], ("demolishing_two_of_three_keeps_the_republic", "the_surviving_building_keeps_its_history",
        "saves_around_the_demolition_keep_the_lineage",
        "rebuilding_around_one_building_keeps_the_republic")),
    "r3_any_building_at_the_address_will_do": ("slots", "save_context_trace.h", [
        ("            if (listed && ReadWorldAnchor(anchor->building, &now) && now.type == anchor->type &&\n"
         "                now.x == anchor->x && now.z == anchor->z) ++standing;\n",
         "            if (listed) ++standing;\n"),
    ], ("a_reused_address_is_not_the_same_building",)),
    "r3_slots_differ_by_case": ("slots", "save_context_trace.h", [
        ("    return _stricmp(left, right) == 0;\n", "    return strcmp(left, right) == 0;\n"),
    ], ("a_slot_is_the_same_slot_in_any_case",)),
    "r3_lost_saves_are_only_counted": ("slots", "save_context_trace.h", [
        ("    if (FindLostSave(folder) >= 0) return;\n", "    return;\n"),
    ], ("a_lost_save_is_not_read_under_its_old_link",)),
    "r3_generations_pass_the_ceiling": ("tables", "stats.cpp", [
        ("            indexed->generation < HISTORY_PERSISTENCE_MAX_GENERATION ? indexed->generation + 1\n",
         "            true ? indexed->generation + 1\n"),
    ], ("the_last_generation_and_id_can_be_read_back",)),
    "r3_midnight_forgets_the_gap": ("worlds", "m1_collector.h", [
        ("        g_m1LateGap = 1;\n", "        g_m1LateGap = 0;\n"),
    ], ("a_gap_on_the_first_tick_of_a_day_is_not_forgotten",)),
    "r3_a_gap_marks_the_day_before": ("worlds", "m1_collector.h", [
        ("        if (dated) return;\n", ""),
    ], ("a_gap_after_midnight_does_not_touch_the_day_before",)),
    "r3_unreadable_types_are_skipped": ("worlds", "stats.cpp", [
        ("            if (tickScale > 0.0) M1AcceptedGap(building); // it may be a factory\n", ""),
    ], ("a_factory_whose_type_is_unreadable_has_a_gap",)),
    # --- Wave 2 ---
    "w2_slot_hash_is_case_sensitive": ("slots", "save_context_trace.h", [
        ("        unsigned value = (unsigned)(foldCase ? SaveFold(text[i]) : text[i]);\n",
         "        unsigned value = (unsigned)text[i];\n"),
    ], ("spellings_of_one_folder_are_one_slot", "Accent_slot_opens_with_the_new_republics_table",
        "Accent_slot_shows_no_old_factory_days", "Accent_slot_shows_no_old_warehouse_days",
        "Cyrillic_slot_opens_with_the_new_republics_table")),
    "w2_only_ascii_letters_fold": ("slots", "save_context_trace.h", [
        ("    return upcase ? upcase(c) : c;\n", "    return c;\n"),
    ], ("spellings_of_one_folder_are_one_slot", "Cyrillic_slot_shows_no_old_factory_days")),
    "w2_old_slot_folders_are_stranded": ("slots", "stats.cpp", [
        ("    PumpOldSlotNames();\n    PumpSaveAssociations();\n",
         "    for (int i = 0; i < g_oldSlotCount; ++i) g_oldSlots[i].settled = 1;\n"
         "    PumpSaveAssociations();\n"),
    ], ("history_under_an_old_slot_name_is_kept",)),
    "w2_water_is_not_linked": ("water", "stats.cpp", [
        ("        if (!pendingWaterAssociated)\n", "        pendingWaterAssociated = true;\n        if (false)\n"),
    ], ("a_treatment_plant_keeps_its_history_under_a_new_save_name",)),
    "w3_water_is_linked_only_when_on": ("water", "stats.cpp", [
        ("        if (!pendingWaterAssociated)\n",
         "        if (!g_statsRuntimeFeatures.water) pendingWaterAssociated = true;\n"
         "        else if (!pendingWaterAssociated)\n"),
    ], ("water_switched_off_does_not_keep_the_slot_for_the_old_republic",)),
    "w3_families_are_not_linked": ("panels", "stats.cpp", [
        ("                pendingPanelAssociated[family] = PanelFamilyAssociateSave(\n",
         "                pendingPanelAssociated[family] = true || PanelFamilyAssociateSave(\n"),
    ], ("the_families_keep_their_history_under_a_new_save_name",)),
    "w3_families_are_linked_only_when_on": ("panels", "stats.cpp", [
        ("                pendingPanelAssociated[family] = PanelFamilyAssociateSave(\n",
         "                pendingPanelAssociated[family] = !PanelFamilyLane(family) || PanelFamilyAssociateSave(\n"),
    ], ("power_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "services_switched_off_do_not_keep_the_slot_for_the_old_republic",
        "farms_switched_off_do_not_keep_the_slot_for_the_old_republic",
        "distribution_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "trash_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "technical_switched_off_do_not_keep_the_slot_for_the_old_republic",
        "construction_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "rail_office_switched_off_does_not_keep_the_slot_for_the_old_republic")),
    "w7_saves_of_job_tickets_are_not_linked": ("panels", "stats.cpp", [
        ("            pendingTicketsAssociated = DoJobTicketsAssociateSave(\n",
         "            pendingTicketsAssociated = true || DoJobTicketsAssociateSave(\n"),
    ], ("job_tickets_keep_their_trips_under_a_new_save_name",)),
    "w7_job_tickets_are_linked_only_when_on": ("panels", "stats.cpp", [
        ("            pendingTicketsAssociated = DoJobTicketsAssociateSave(\n",
         "            pendingTicketsAssociated = !DoJobTicketsEnabled() || DoJobTicketsAssociateSave(\n"),
    ], ("job_tickets_switched_off_do_not_keep_the_slot_for_the_old_republic",)),
    "w7_a_trip_nobody_watched_counts": ("panels", "do_job_tickets.cpp", [
        ("    if (g_context.elapsedWeight != 0.0) ForgetVehicles(true);\n", ""),
    ], ("a_trip_through_an_empty_list_is_on_no_ticket",)),
    "w7_a_pause_ends_every_trip": ("panels", "do_job_tickets.cpp", [
        ("    if (g_context.elapsedWeight != 0.0) ForgetVehicles(true);\n", "    ForgetVehicles(true);\n"),
    ], ("a_trip_through_an_empty_list_in_a_pause_is",)),
    "w5_a_load_brings_a_day_of_trash": ("panels", "building_lane.cpp", [
        ("|| !series->hasLevel || !sample->hasLevel) return;", "|| !sample->hasLevel) return;"),
        ("bucket->gap = series->closedOrdinal + 1 != bucket->ordinal || lane->gapOrdinal == bucket->ordinal;",
         "bucket->gap = lane->gapOrdinal == bucket->ordinal;"),
    ], ("a_loaded_save_is_not_a_day_of_trash",)),
    "w3_a_failed_walk_hides_the_load": ("panels", "stats.cpp", [
        ("    BeginPanelFamilies(snapshot, active, NAN);", "    if (!active) return;\n    BeginPanelFamilies(snapshot, active, NAN);"),
    ], ("a_failed_walk_during_a_load_shows_nothing",)),
    "w3_nobodys_time_is_forgotten": ("panels", "building_lane.cpp", [
        ("        NoteUnsettled(lane, context);\n", ""),
    ], ("a_day_that_began_with_an_empty_list_is_not_whole", "nor_is_one_that_ended_with_it")),
    "w3_nobodys_midnight_is_forgotten": ("panels", "building_lane.cpp", [
        ("    if (!sameDay) lane->pendingGap = 1;", "    (void)0;"),
    ], ("a_day_that_began_with_an_empty_list_is_not_whole",)),
    "w3_a_pause_needs_a_context": ("panels", "stats.cpp", [
        ("            panelWeight = (double)step / period;\n",
         "            if (contextReady) panelWeight = (double)step / period;\n"),
    ], ("an_empty_list_in_a_pause_spoils_nothing",)),
    "w3_only_the_first_call_counts": ("panels", "stats.cpp", [
        ("        out->items[out->count].produced = captured->resources[i].produced;\n",
         "        out->items[out->count].produced = captured->resources[i].callsite1Produced;\n"),
    ], ("both_calls_of_the_factory_tick_count",)),
    "w3_a_full_frame_is_idleness": ("panels", "stats.cpp", [
        ("                 (captured ? captured->complete : !g_transactionFrame.incomplete) ? 1 : 0;\n",
         "                 (captured ? captured->complete : 1) ? 1 : 0;\n"),
    ], ("a_full_frame_makes_only_the_missing_unknown",)),
    "w3_transactions_of_nobody_are_ignored": ("panels", "stats.cpp", [
        ("                 !g_transactionFrame.unattributed &&\n                 (captured ?",
         "                 (captured ?"),
    ], ("transactions_of_nobody_leave_everybody_unknown",)),
    "w3_an_unreadable_summary_is_ignored": ("panels", "stats.cpp", [
        ("                 (captured ? captured->complete : !g_transactionFrame.incomplete) ? 1 : 0;\n",
         "                 (captured ? 1 : !g_transactionFrame.incomplete) ? 1 : 0;\n"),
    ], ("an_unreadable_summary_is_not_idleness",)),
    "w2_water_rate_is_a_plain_mean": ("water", "water_history.cpp", [
        ("    bucket->rateWeighted += sample->rate * weight;\n",
         "    bucket->rateWeighted += sample->rate * bucket->weight / bucket->intervals;\n"),
    ], ("water_rate_is_weighted_by_time",)),
    "w2_water_reads_no_number_as_zero": ("water", "water_history.cpp", [
        ("    sample->rate = *(float*)(building + g_config.processingRateOffset);\n",
         "    sample->rate = *(float*)(building + g_config.processingRateOffset);\n"
         "    if (!_finite(sample->rate)) sample->rate = 0.0;\n"),
    ], ("a_rate_that_is_no_number_is_a_gap_for_that_plant",)),
    "w2_water_admits_any_recipe": ("water", "water_history.cpp", [
        ("        !RecipeContains(typeDesc, g_config.productionRecipesOffset, expected)) return READ_NOT_A_PLANT;\n",
         "        false) return READ_NOT_A_PLANT;\n"),
    ], ("another_recipe_is_not_a_water_plant",)),
    "w2_water_forgets_unreadable_plants": ("water", "water_history.cpp", [
        ("    else if (!g_unidentified)\n", "    else\n"),
        ("        known->seen = 1;\n        known->missed = 0;\n", "        {}\n"),
    ], ("a_lost_registry_does_not_retire_plants",)),
    "w2_water_follows_the_slot": ("slots", "history_persistence.cpp", [
        ("    if (HistoryPersistenceSlotAsOf(lane->kind, folder, lane->loadState, resolved, capacity))\n",
         "    if (strcmp(lane->kind, \"water\") != 0 &&\n"
         "        HistoryPersistenceSlotAsOf(lane->kind, folder, lane->loadState, resolved, capacity))\n"),
    ], ("reused_water_slot_shows_no_old_days", "reused_water_slot_leaves_the_old_rows_where_they_were")),
    "w2_water_replacement_inherits": ("replaced", "water_history.cpp", [
        ("    if (series && !series->gone && (!series->building || series->building == building))\n",
         "    if (series)\n"),
    ], ("water_replaced_after_an_absence_starts_afresh", "water_replaced_at_once_starts_afresh")),
    "w2_water_slots_never_reclaimed": ("caps", "water_history.cpp", [
        ("            if (g_series[i].gone) series = &g_series[i];\n", "            {}\n"),
    ], ("demolished_water_give_up_their_slots",)),
    "w2_skipped_plants_have_whole_days": ("water", "water_history.cpp", [
        ("    if (g_context.elapsedWeight > 0.0) OpenBucket(series)->invalid = 1;\n", ""),
    ], ("a_plant_whose_type_is_unreadable_has_a_gap", "a_plant_outside_the_registry_has_a_gap",
        "a_plant_that_faults_has_a_gap", "a_gap_before_the_first_good_tick_counts")),
    "w2_a_plant_outside_the_registry_is_skipped": ("water", "stats.cpp", [
        ("            WaterHistoryRecordUnread(building, type); // its definition is not in the registry\n",
         "            {}\n"),
    ], ("a_plant_outside_the_registry_has_a_gap",)),
    "w2_a_pause_spoils_the_day": ("water", "water_history.cpp", [
        ("    if (g_context.elapsedWeight > 0.0) OpenBucket(series)->invalid = 1;\n",
         "    OpenBucket(series)->invalid = 1;\n"),
    ], ("a_plant_unread_in_a_pause_has_no_gap",)),
    "w2_metric_coverage_is_dropped": ("frame", "m1_collector.h", [
        ("        values[i].observedDays = (unsigned short)(observations[i] < 65535 ? observations[i] : 65535);\n", ""),
    ], ("factory_frames_know_the_days_of_each_metric",)),
    # --- the lists of the dashboard, by place instead of by building
    "w7_a_list_begins_with_the_oldest_days": ("caps", "station_history.cpp", [
        ("&source->days[count - out->dayCount + i];", "&source->days[i];"),
    ], ("the_lists_agree_with_the_panels",)),
    "w7_a_list_has_the_neighbours_plant": ("sessions", "heat_history.cpp", [
        ("        if (found) HistoryCopyTail(out, g_published[index], maxDays);\n", "        if (found) HistoryCopyTail(out, g_published[index + 1], maxDays);\n"),
    ], ("the_lists_agree_with_the_panels",)),
    "b4_storage_replacement_inherits": ("replaced", "storage_history.cpp", [
        ("    bool rebuilt = identity->missedScans >= STORAGE_IDENTITY_STALE_TICKS ||\n"
         "        (identity->building && identity->building != sample->building);\n",
         "    bool rebuilt = false;\n"),
    ], ("storage_replaced_after_an_absence_starts_afresh",
        "storage_replaced_at_once_starts_afresh")),
    "b4_storage_unreadable_counts_as_gone": ("replaced", "storage_history.cpp", [
        ("                g_identities[i].lastSeenTick = g_dispatch.observationTick;\n", "                {}\n"),
    ], ("storage_unreadable_for_a_while_is_not_replaced",)),
    "b4_station_replacement_inherits": ("replaced", "station_history.cpp", [
        ("    bool rebuilt = identity->missedScans >= STORAGE_IDENTITY_STALE_TICKS ||\n"
         "        (identity->building && identity->building != sample->building);\n",
         "    bool rebuilt = false;\n"),
    ], ("station_replaced_after_an_absence_starts_afresh",
        "station_replaced_at_once_starts_afresh")),
    "b4_station_unreadable_counts_as_gone": ("replaced", "station_history.cpp", [
        ("                g_identities[i].lastSeenTick = g_dispatch.observationTick;\n", "                {}\n"),
    ], ("station_unreadable_for_a_while_is_not_replaced",)),
    "b4_mine_replacement_inherits": ("replaced", "mine_history.cpp", [
        ("    bool rebuilt = identity->missedScans >= MINE_IDENTITY_STALE_TICKS ||\n"
         "        (identity->building && identity->building != sample->building);\n",
         "    bool rebuilt = false;\n"),
    ], ("mine_replaced_after_an_absence_starts_afresh",
        "mine_replaced_at_once_starts_afresh")),
    "b4_mine_unreadable_counts_as_gone": ("replaced", "mine_history.cpp", [
        ("                g_identities[i].lastSeenTick = g_dispatch.observationTick;\n", "                {}\n"),
    ], ("mine_unreadable_for_a_while_is_not_replaced",)),
    "b4_heat_replacement_inherits": ("replaced", "heat_history.cpp", [
        ("    if (series && !series->gone && (!series->building || series->building == building))\n",
         "    if (series)\n"),
    ], ("heat_replaced_after_an_absence_starts_afresh", "heat_replaced_at_once_starts_afresh")),
}


class Stage1Regressions(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._directory = tempfile.TemporaryDirectory(prefix="stage1-", ignore_cleanup_errors=True)
        cls.addClassCleanup(cls._directory.cleanup)
        cls.workspace = pathlib.Path(cls._directory.name)
        cls.toolchain = native_toolchain.find(cls.workspace)
        if cls.toolchain is None:
            raise unittest.SkipTest("needs MSVC on Windows, or zig and wine on Linux")
        cls.addClassCleanup(cls.toolchain.close)
        cls.workers = max(1, min(8, (os.cpu_count() or 2) - 1))
        cls.objects = cls.workspace / "objects"
        cls.objects.mkdir()
        with concurrent.futures.ThreadPoolExecutor(cls.workers) as pool:
            list(pool.map(lambda source: cls.toolchain.compile(
                ROOT / source, cls.object(source), ROOT), (HARNESS, *SOURCES)))

    @classmethod
    def object(cls, source):
        return cls.objects / (pathlib.Path(source).stem + cls.toolchain.object_suffix)

    def run_harness(self, name, replacements, *group):
        directory = self.workspace / name
        directory.mkdir(exist_ok=True)
        executable = directory / "stage1_regression_harness.exe"
        self.toolchain.link([replacements.get(source, self.object(source))
                             for source in (HARNESS, *SOURCES)], executable)
        data = directory / "data"
        data.mkdir()
        completed = self.toolchain.run(executable, data, *group)
        checks = {name: int(value) for name, value in CHECK.findall(completed.stdout)}
        return completed, checks

    def mutate(self, name):
        _, source, edits, _ = MUTATIONS[name]
        directory = self.workspace / f"{name}-src"
        directory.mkdir()
        text = (ROOT / source).read_text(encoding="utf-8")
        for anchor, replacement in edits:
            self.assertEqual(1, text.count(anchor),
                             f"{name}: the anchor no longer matches exactly once in {source}; "
                             f"re-anchor the mutation rather than dropping it\n{anchor}")
            text = text.replace(anchor, replacement)
        compiled = source
        if source in HARNESS_CHAIN:
            # Quoted includes resolve beside the including file first.
            for member in HARNESS_CHAIN:
                shutil.copyfile(ROOT / member, directory / member)
            compiled = HARNESS
        (directory / source).write_text(text, encoding="utf-8", newline="\n")
        output = directory / self.object(compiled).name
        self.toolchain.compile(directory / compiled, output, ROOT)
        return {compiled: output}

    def test_sampler_faults(self):
        completed, checks = self.run_harness("faults", {}, "faults")
        detail = completed.stdout + completed.stderr
        self.assertEqual(0, completed.returncode, detail)
        for claim in ("warehouse_gap", "station_gap", "station_probe_skips_bad_person",
                      "mine_optional_reads", "heat_optional_stock", "water_gap",
                      "no_history_queries", "vehicle_recovery", "vehicle_optional_reads",
                      "vehicle_parent_gap", "no_vehicle_queries", "only_fixture_reads_faulted"):
            self.assertEqual(1, checks.get(claim), detail)

    def test_sampling_budget(self):
        completed, checks = self.run_harness("sampling", {}, "budget")
        detail = completed.stdout + completed.stderr
        self.assertEqual(0, completed.returncode, detail)
        for claim in ("collision_and_duplicate_order", "tracked_addresses_release_last_owner",
                      "perf_window", "other_threads_never_probe_the_live_world", "optional_probes_are_guarded",
                      "sampling_keeps_metrics", "no_per_factory_queries",
                      "unreadable_optional_metrics_are_local", "stale_resource_is_not_accepted",
                      "heat_sampling_without_queries", "identity_and_town_without_queries"):
            self.assertEqual(1, checks.get(claim), detail)

    def test_every_claim_holds(self):
        completed, checks = self.run_harness("fixed", {})
        detail = f"\n{completed.stdout}\n{completed.stderr}"
        named = {claim for _, _, _, claims in MUTATIONS.values() for claim in claims}
        self.assertLessEqual(named, set(checks), f"the harness no longer reports a claim{detail}")
        self.assertEqual([], sorted(name for name, value in checks.items() if not value), detail)
        self.assertEqual(0, completed.returncode, detail)

    def test_each_fix_backed_out_turns_its_claims_red(self):
        def attempt(name):
            return self.run_harness(name, self.mutate(name), MUTATIONS[name][0])

        with concurrent.futures.ThreadPoolExecutor(max(1, self.workers // 2)) as pool:
            pending = {name: pool.submit(attempt, name) for name in MUTATIONS}
        for name, future in pending.items():
            with self.subTest(mutation=name):
                completed, checks = future.result()
                detail = f"\n{completed.stdout}\n{completed.stderr}"
                self.assertNotEqual(0, completed.returncode, detail)
                for claim in MUTATIONS[name][3]:
                    self.assertEqual(0, checks.get(claim),
                                     f"{claim} still passes with the fix backed out{detail}")


if __name__ == "__main__":
    unittest.main()
