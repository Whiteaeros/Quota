# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Power plants, services, farms, road and train distribution offices and their job tickets, container
stands, technical services, construction offices, and the hook that draws all of them but the first.

wave3_harness.cpp lays buildings out in memory as the 2026-11-24 build does, plays them through
the real collectors, files and panels, and executes the game's own 62 bytes around the call the
hook redirects.  As in test_wave2_panels.py every claim is also shown to fail when the code
behind it is backed out.  What the offsets mean is checked by verify_rvas.py, not here.

Runs on Windows (MSVC) and on Linux (zig + wine); see native_toolchain.py.
"""

import concurrent.futures
import os
import pathlib
import re
import shutil
import struct
import tempfile
import unittest

import native_toolchain


ROOT = pathlib.Path(__file__).resolve().parent
HARNESS = "wave3_harness.cpp"
# stats_render.cpp and stats_dashboard.cpp are absent on purpose: the harness includes them.
SOURCES = (
    "stats_localization.cpp", "heat_probe.cpp", "heat_history.cpp", "heat_transaction_probe.cpp",
    "history_persistence.cpp", "history_binning.cpp", "storage_span_ring.cpp", "mine_history.cpp",
    "tsm_util.cpp", "water_history.cpp", "water_probe.cpp", "building_lane.cpp",
    "panel_families.cpp", "do_job_tickets.cpp", "station_history.cpp",
)
CHECK = re.compile(r"^CHECK (\w+)=(\d)$", re.MULTILINE)
RENDER, LANE, FAMILY = "stats_render.cpp", "building_lane.cpp", "panel_families.cpp"
JOBS, WINDOW = "do_job_tickets.cpp", "stats_dashboard.cpp"
HOUSES = ("shop", "school", "farm", "power", "office", "stand", "technical", "construction",
          "rail")
ARCHIVES = (200, 1600, 3200)
# The font of the panels, if the game is installed: the harness then measures every text with it.
SHIPPED_FONT = pathlib.Path(os.environ.get("STATS_ARIAL_FNT") or os.path.expanduser(
    "~/.local/share/Steam/steamapps/common/SovietRepublic/media_soviet/fontsbitmap/data/arial.fnt"))
# What the harness says of the panels in another language.
TRANSLATED = {"history_buttons_share_the_factory_margin", "the_lanes_check_themselves", "job_tickets_check_themselves", "translated_panels_do_not_collide", "every_text_ends_before_the_scrollbar",
              "ordinary_captions_are_in_the_panel_font", "a_long_caption_is_in_smaller_letters", "a_long_summary_takes_two_rows",
              "every_tooltip_is_inside_the_frame", "every_tooltip_is_on_the_screen",
              "every_domain_keeps_its_tooltip_in_sight", "the_button_has_a_place_at_every_scale",
              "tickets_fit_the_window_at_every_scale"}
STATES = ("demolished", "unfinished", "nearly_finished", "rebuilt", "inactive")

def EACH(*claims):
    """The same claim about an office with trucks and about one with trains."""
    return tuple(claim.format(kind) for kind in ("truck", "train") for claim in claims)


# name -> (source, [(anchor, replacement)], claims that must go red)
MUTATIONS = {
    "plants_claim_the_whole_store": (FAMILY, [
        ("plant.days += walk.draws[i].quantity / burn;", "plant.days += walk.draws[i].quantity / plant.burn;"),
    ], ("two_plants_share_one_fuel_supply", "shared_fuel_is_critical_before_two_days", "private_fuel_and_inactive_neighbours",
        "only_the_same_store_shares_unequal_burn")),
    "shared_fuel_survives_load": (FAMILY, [
        (" || settled != loadState) return -1.0;", ") return -1.0;"),
    ], ("shared_fuel_waits_for_a_settled_walk",)),
    "dashboard_ignores_shared_fuel": (WINDOW, [
        ("burned > 0.0 ? PanelSharedRunway(of->building, g_context.loadState) : -1.0", "-1.0"),
    ], ("shared_fuel_is_critical_before_two_days",)),
    "power_has_only_its_own_coal": (FAMILY, [
        ("        stock += ConnectedStock::Read(building, fuel, false, stock).quantity;", ""),
    ], ("conveyors_give_power_six_workdays_once",)),
    "heat_has_only_its_own_coal": ("heat_history.cpp", [
        ("        *quantity += supply.quantity;", ""),
    ], ("conveyors_give_heat_six_workdays_once",)),
    # --- what a day says
    "a_place_is_rounded_up": (FAMILY, [
        ("raw > 0.0 ? (int)raw : 0;", "raw > 0.0 ? (int)(raw + 0.5) : 0;"),
    ], ("shop_people_are_served_up_to_the_open_places",)),
    "tills_below_zero_are_unreadable": (FAMILY, [
        ("if (quantity < 0.0) quantity = 0.0;", "if (quantity < 0.0) return false;"),
    ], ("shop_stock_and_share_of_the_day_without_it",)),
    "a_water_tank_is_a_shelf": (FAMILY, [
        ("if (kind == PF_S_KIND_WATER || kind == PF_S_KIND_SEWAGE) continue;", ""),
    ], ("shop_stock_and_share_of_the_day_without_it",)),
    "goods_switched_off_are_sold_out": (FAMILY, [
        ("if (limited > 0.5 && !(share > 0.0)) continue; // switched off here", ""),
    ], ("shop_goods_it_does_not_sell_are_not_sold_out",)),
    "everybody_is_ordinary_staff": (FAMILY, [
        ("if (At<unsigned char>(people[i], PF_P_SPECIALIST)) ++found;", "if (false) ++found;"),
    ], ("teachers_and_doctors_are_told_from_the_staff", "a_reactor_burns_nuclear_fuel_not_water")),
    "unseen_fuel_is_no_fuel": (FAMILY, [
        ("if (fuel && (burned > 0.0 || !(made > 0.0)))", "if (fuel)"),
    ], ("power_without_seen_fuel_leaves_the_fuel_unknown",)),
    "waste_is_a_fuel": (FAMILY, [
        ('if (fuel && ResourceIs(fuel, "waste")) fuel = NULL;', ""),
    ], ("no_fuel_is_claimed_where_none_is_known",)),
    "cooling_water_is_a_fuel": (FAMILY, [
        ('!ResourceIs(resource, "water") &&', ""),
    ], ("a_reactor_burns_nuclear_fuel_not_water",)),
    "a_missed_transaction_is_idleness": (FAMILY, [
        ("if (transactions && transactions->known && g_weight > 0.0)", "if (transactions && g_weight > 0.0)"),
    ], ("a_missed_transaction_is_not_a_zero",)),
    "part_of_a_day_is_the_day": (LANE, [
        ("if (sum->intervals != bucket->intervals) continue;",
         "if (!(sum->weight > 0.0)) continue;"),
    ], ("a_missed_transaction_is_not_a_zero", "power_without_seen_fuel_leaves_the_fuel_unknown",
        "the_lanes_check_themselves")),
    "trailers_and_strangers_are_machines": (FAMILY, [
        ("if (!machine || At<const void*>(machine, PF_V_PARENT) ||\n"
         "                At<const void*>(machine, PF_V_HOME) != farm) continue;", "if (!machine) continue;"),
    ], ("farm_machines_on_a_job",)),
    "a_machine_between_two_legs_is_at_home": (FAMILY, [
        ("if (route != At<const void* const*>(machine, PF_V_ROUTE_END)) destination = *route;", ""),
    ], ("farm_machines_on_a_job",)),
    "an_unfinished_field_counts": (FAMILY, [
        ("!(At<float>(field, g_config.completionOffset) >= 0.999f)) continue;", "false) continue;"),
    ], ("farm_fields_are_averaged_when_they_exist",)),
    "no_fields_is_no_growth": (FAMILY, [
        ("if (!fields) return LANE_SAMPLED;", "if (!fields) fields = 1;"),
    ], ("a_farm_without_fields_has_no_growth",)),
    # --- distribution offices
    "a_visitor_works_here": (FAMILY, [
        ("if (!vehicle || At<const void*>(vehicle, PF_V_PARENT) ||\n"
         "                At<const void*>(vehicle, PF_V_HOME) != office) continue;",
         "if (!vehicle || At<const void*>(vehicle, PF_V_PARENT)) continue;"),
    ], ("vehicles_out_are_those_not_standing_at_home",)),
    "a_trailer_is_a_vehicle": (FAMILY, [
        ("if (!vehicle || At<const void*>(vehicle, PF_V_PARENT) ||\n", "if (!vehicle ||\n"),
    ], ("vehicles_out_are_those_not_standing_at_home", "crumbs_are_no_cargo")),
    "only_a_vehicle_on_the_road_is_out": (FAMILY, [
        ("if (At<const void*>(vehicle, PF_V_STANDS_IN) == office)", "if (At<const void*>(vehicle, PF_V_STANDS_IN))"),
    ], ("vehicles_out_are_those_not_standing_at_home",)),
    "crumbs_are_cargo": (FAMILY, [("carried >= PF_CARGO_NONE", "carried > 0.0")], ("crumbs_are_no_cargo",)),
    "a_vehicle_on_board_is_cargo": (FAMILY, [
        ("if (At<int>(resource, PF_R_UNIT) < 0) continue; // no goods; the panel skips them too", ""),
    ], ("a_vehicle_parked_with_cargo_is_seen",)),
    "trailers_carry_nothing": (FAMILY, [
        ("        for (int i = -1; i < count; ++i)\n", "        for (int i = -1; i < 0; ++i)\n"),
    ], ("crumbs_are_no_cargo", "a_load_is_of_what_can_be_taken_of_that_good")),
    "every_good_takes_the_same_room": (FAMILY, [
        ("PF_VT_CAPACITY) * share *\n"
         "                            At<float>(resource, PF_R_COEFFICIENT + (size_t)kind * PF_R_COEFFICIENT_STEP);",
         "PF_VT_CAPACITY) * share;"),
    ], ("a_load_is_of_what_can_be_taken_of_that_good",)),
    "the_whole_vehicle_is_for_every_good": (FAMILY, [
        ("const double share = whole ? 1.0 : At<float>(entry, 12);", "const double share = 1.0;"),
    ], ("a_load_is_of_what_can_be_taken_of_that_good",)),
    "refuse_has_a_capacity": (FAMILY, [
        ("if (kind == PF_S_KIND_REFUSE || (good && good != resource)) mixed = true;",
         "if (good && good != resource) mixed = true;"),
    ], ("a_load_is_of_what_can_be_taken_of_that_good",)),
    "nobody_looks_into_a_parked_vehicle": (FAMILY, [
        ("if (load.laden) ++found.parkedLaden;", ""),
    ], ("a_vehicle_parked_with_cargo_is_seen", "an_office_says_first_what_stops_it")),
    "a_good_nobody_offers_is_missing": (FAMILY, [
        ("if (good == offers || from[good] == i) return;",
         "if (good == offers) { if (offers >= OFFICE_GOODS_LIMIT) return; offered[offers] = resource;\n"
         "                                from[offers] = -1; stock[offers++] = -1.0; }\n"
         "                            if (from[good] == i) return;"),
    ], ("goods_gone_are_those_it_is_to_bring",)),
    "a_store_supplies_itself": (FAMILY, [
        ("if (good == offers || from[good] == i) return;", "if (good == offers) return;"),
    ], ("goods_gone_are_those_it_is_to_bring",)),
    "the_border_runs_out": (FAMILY, [
        ("if (unload && At<int>(typeDesc, g_config.typeDescTypeOffset) == PF_BORDER) continue;", ""),
    ], ("goods_gone_are_those_it_is_to_bring",)),
    "a_site_runs_out": (FAMILY, [
        ("At<float>(building, g_config.completionOffset) >= 1.0f &&", "true &&"),
    ], ("goods_gone_are_those_it_is_to_bring", "a_source_that_is_unfinished_offers_nothing",
        "a_destination_that_is_unfinished_lacks_nothing")),
    "a_half_that_is_off_counts": (FAMILY, [
        ("if (!At<unsigned char>(station, PF_D_ACTIVE) || !typeDesc) continue;", "if (!typeDesc) continue;"),
    ], ("goods_gone_are_those_it_is_to_bring",)),
    "ticks_mean_nothing": (FAMILY, [
        ("== resource) return !any;\n    return any;", "== resource) return !any;\n    return true;"),
    ], ("goods_gone_are_those_it_is_to_bring",)),
    "a_factory_is_brought_its_own_product": (FAMILY, [
        ("if (!ReadVector(typeDesc, recipe, stride, ENTRY_LIMIT, &goods, &ticked, false)) return false;", ""),
    ], ("goods_gone_are_those_it_is_to_bring",)),
    "refuse_is_stock": (FAMILY, [
        ("if (kind == PF_S_KIND_REFUSE && !refuse) continue;", ""),
    ], ("goods_gone_are_those_it_is_to_bring", "thirty_refuse_bins_are_no_obstacle")),
    "a_trace_is_stock": (FAMILY, [
        ("if (stock[good] < PF_STOCK_NONE)", "if (!(stock[good] > 0.0))"),
    ], ("goods_gone_are_those_it_is_to_bring",)),
    "no_destinations_is_no_shortage": (FAMILY, [
        ("    if (!goods) return LANE_SAMPLED; // nothing to bring anybody is not everybody well supplied\n", ""),
    ], ("no_destinations_is_not_well_supplied", "an_office_without_vehicles_has_measured_zeros")),
    "an_invalid_assignment_counts": (FAMILY, [
        ("if (!At<unsigned char>(assignment, PF_A_VALID)) continue;", ""),
    ], ("an_invalid_assignment_is_no_source", "an_invalid_assignment_is_no_destination",
        "nothing_is_read_through_an_invalid_assignment")),
    "an_invalid_source_counts": (FAMILY, [
        ("if (!At<unsigned char>(assignment, PF_A_VALID)) continue;",
         "if (unload && !At<unsigned char>(assignment, PF_A_VALID)) continue;"),
    ], ("an_invalid_assignment_is_no_source",)),
    "an_invalid_destination_counts": (FAMILY, [
        ("if (!At<unsigned char>(assignment, PF_A_VALID)) continue;",
         "if (!unload && !At<unsigned char>(assignment, PF_A_VALID)) continue;"),
    ], ("an_invalid_assignment_is_no_destination",)),
    "an_invalid_assignment_ends_the_list": (FAMILY, [
        ("if (!At<unsigned char>(assignment, PF_A_VALID)) continue;",
         "if (!At<unsigned char>(assignment, PF_A_VALID)) break;"),
    ], ("a_second_source_covers_for_an_invalid_one",)),
    "an_invalid_assignment_is_read_first": (FAMILY, [
        ("if (!At<unsigned char>(assignment, PF_A_VALID)) continue; // before anything it points to\n"
         "                const void* building = At<const void*>(assignment, PF_A_BUILDING);\n",
         "const void* building = At<const void*>(assignment, PF_A_BUILDING);\n"
         "                if (building && At<unsigned char>(building, PF_B_DEMOLISHED)) continue;\n"
         "                if (!At<unsigned char>(assignment, PF_A_VALID)) continue;\n"),
    ], ("nothing_is_read_through_an_invalid_assignment",)),
    "sixteen_stores_are_enough": (FAMILY, [
        ("#define STORAGE_LIMIT 64", "#define STORAGE_LIMIT 16"),
    ], ("thirty_refuse_bins_are_no_obstacle",)),
    "an_unread_destination_hides_the_fleet": (FAMILY, [
        ("if (!ReadDestinations(building, &goods, &gone)) return LANE_SAMPLED;",
         "if (!ReadDestinations(building, &goods, &gone)) return LANE_UNREADABLE;"),
    ], ("a_wild_assignment_costs_only_the_destinations", "a_corrupt_allocation_is_not_an_absent_one")),
    "only_a_destination_must_be_in_operation": (FAMILY, [
        ("if (!IsInOperation(building)) continue;", "if (unload && !IsInOperation(building)) continue;"),
    ], tuple(f"a_source_that_is_{state}_offers_nothing" for state in STATES)),
    "only_a_source_must_be_in_operation": (FAMILY, [
        ("if (!IsInOperation(building)) continue;", "if (!unload && !IsInOperation(building)) continue;"),
    ], tuple(f"a_destination_that_is_{state}_lacks_nothing" for state in STATES)),
    "nearly_finished_is_finished": (FAMILY, [
        ("At<float>(building, g_config.completionOffset) >= 1.0f &&",
         "At<float>(building, g_config.completionOffset) >= 0.999f &&"),
    ], ("a_source_that_is_nearly_finished_offers_nothing", "a_destination_that_is_nearly_finished_lacks_nothing")),
    "what_is_demolished_still_trades": (FAMILY, [
        ("return !At<unsigned char>(building, PF_B_DEMOLISHED) &&", "return"),
    ], ("a_source_that_is_demolished_offers_nothing", "a_destination_that_is_demolished_lacks_nothing")),
    "what_is_rebuilt_still_trades": (FAMILY, [
        ("!At<const void*>(building, PF_B_REBUILD_JOB) &&", ""),
    ], ("a_source_that_is_rebuilt_offers_nothing", "a_destination_that_is_rebuilt_lacks_nothing")),
    "what_is_inactive_still_trades": (FAMILY, [
        ("&& !At<unsigned char>(building, PF_B_INACTIVE);", ";"),
    ], ("a_source_that_is_inactive_offers_nothing", "a_destination_that_is_inactive_lacks_nothing")),
    "a_corrupt_allocation_is_none": (FAMILY, [
        ("&entries, &count, ask) ||\n"
         "            !ReadVector(record, PF_S_ALLOCATIONS, PF_S_ENTRY_STRIDE, ENTRY_LIMIT, &allocations, &allocated, ask))\n"
         "            return false;\n",
         "&entries, &count, ask)) return false;\n"
         "        if (!ReadVector(record, PF_S_ALLOCATIONS, PF_S_ENTRY_STRIDE, ENTRY_LIMIT, &allocations, &allocated, ask))\n"
         "            allocated = 0;\n"),
    ], ("a_corrupt_allocation_is_not_an_absent_one",)),
    "an_absent_allocation_is_corrupt": (FAMILY, [
        ("&allocations, &allocated, ask))\n", "&allocations, &allocated, ask) || !allocated)\n"),
    ], ("a_store_without_allocations_can_be_read",)),
    "a_unit_of_no_type_has_no_room": (FAMILY, [
        ("if (kind < 0 || kind > PF_VT_KIND_NONE) unknown = true;", ""),
    ], ("even_if_it_is_empty",)),
    "cargo_needs_no_room": (FAMILY, [
        ("if (!FiniteNonnegative(space) || (carried > 0.0 && !(space > 0.0))) unknown = true;", ""),
    ], ("a_trailer_of_no_known_capacity_has_an_unknown_load",)),
    "what_is_not_known_has_no_room": (FAMILY, [
        ("if (kind < 0 || kind > PF_VT_KIND_NONE) unknown = true;", ""),
        ("if (!FiniteNonnegative(space) || (carried > 0.0 && !(space > 0.0))) unknown = true;", ""),
    ], ("a_trailer_of_no_type_has_an_unknown_load",)),
    "a_tractor_without_room_is_unknown": (FAMILY, [
        ("if (kind < 0 || kind > PF_VT_KIND_NONE) unknown = true;",
         "if (kind < 0 || kind >= PF_S_KIND_COUNT) unknown = true;"),
    ], ("a_tractor_without_room_is_no_unknown",)),
    "the_first_good_is_the_load": (FAMILY, [
        ("if (kind == PF_S_KIND_REFUSE || (good && good != resource)) mixed = true;",
         "if (!good && kind == PF_S_KIND_REFUSE) mixed = true;"),
    ], ("two_goods_at_once_are_not_one_load",)),
    "a_share_is_a_count": (RENDER, [
        ("        else if (lane->ratio && days) quantity /= capacity;\n", ""),
    ], ("shares_are_of_what_there_was",)),
    "a_share_of_nothing_is_none": (RENDER, [
        ("        if (lane->ratio && days && !(capacity > 0.0)) days = 0; // a share of nothing\n"
         "        else if (lane->ratio && days) quantity /= capacity;\n",
         "        if (lane->ratio && days && capacity > 0.0) quantity /= capacity;\n"),
    ], ("shares_are_of_what_there_was",)),
    "what_stops_an_office_comes_last": (RENDER, [
        ("    if (values[OFFICE_PARKED_LADEN].quantity >= 0.05f)\n", "    if (false)\n"),
    ], ("an_office_says_first_what_stops_it",)),
    # --- container stands
    "the_first_look_counts_everything": (LANE, [
        ("|| !series->hasLevel || !sample->hasLevel) return;", "|| !sample->hasLevel) return;"),
        ("bucket->gap = series->closedOrdinal + 1 != bucket->ordinal || lane->gapOrdinal == bucket->ordinal;",
         "bucket->gap = lane->gapOrdinal == bucket->ordinal;"),
    ], ("what_was_there_before_is_not_new", "a_load_is_no_trash", "a_new_stand_starts_with_what_it_holds",
        "counting_starts_over_after_an_unread_tick", "counting_starts_over_when_it_was_not_met",
        "counting_starts_over_after_an_unsettled_context", "counting_starts_over_after_a_rebuild")),
    "a_gap_lands_on_the_next_day": (LANE, [
        ("|| !series->hasLevel || !sample->hasLevel) return;", "|| !sample->hasLevel) return;"),
    ], ("counting_starts_over_after_an_unread_tick", "counting_starts_over_when_it_was_not_met",
        "counting_starts_over_after_an_unsettled_context", "counting_starts_over_after_a_rebuild")),
    "an_unread_tick_keeps_the_level": (LANE, [
        ("        if (lane->context.elapsedWeight != 0.0) known->hasLevel = 0;\n", ""),
    ], ("counting_starts_over_after_an_unread_tick", "counting_starts_over_after_a_rebuild")),
    "an_unmet_stand_keeps_its_level": (LANE, [
        ("    if (weight != 0.0) ForgetLevels(lane, true);\n", ""),
    ], ("counting_starts_over_when_it_was_not_met",)),
    "unsettled_time_keeps_the_level": (LANE, [
        ("return; // a pause\n    ForgetLevels(lane, false);\n", "return; // a pause\n"),
    ], ("counting_starts_over_after_an_unsettled_context",)),
    "an_unmeasured_tick_moves_no_level": (LANE, [
        ("if (weight != 0.0 || !series->hasLevel)", "if (weight > 0.0 || !series->hasLevel)"),
    ], ("counting_starts_where_an_unmeasured_tick_ended",)),
    "a_pause_moves_the_level": (LANE, [
        ("if (weight != 0.0 || !series->hasLevel)", "if (true)"),
    ], ("a_pause_neither_loses_nor_adds_trash",)),
    "a_failed_look_in_a_pause_starts_over": (LANE, [
        ("if (lane->context.elapsedWeight != 0.0) known->hasLevel = 0;", "known->hasLevel = 0;"),
    ], ("a_pause_neither_loses_nor_adds_trash",)),
    "nobody_met_in_a_pause_starts_over": (LANE, [
        ("    if (weight != 0.0) ForgetLevels(lane, true);\n", "    ForgetLevels(lane, true);\n"),
    ], ("a_pause_neither_loses_nor_adds_trash",)),
    "a_pause_takes_a_stand_off_the_list": (LANE, [
        ("if (weight > 0.0 && !lane->unidentified && ++series->missed", "if (!lane->unidentified && ++series->missed"),
    ], ("nothing_goes_stale_in_a_pause",)),
    "nothing_ever_leaves": (LANE, [
        ("if (weight > 0.0 && !lane->unidentified && ++series->missed", "if (false && ++series->missed"),
    ], ("what_is_gone_still_leaves",)),
    "nearly_all_of_a_day_is_the_day": (LANE, [
        ("if (sum->intervals != bucket->intervals) continue;",
         "if (!(sum->weight >= bucket->weight * (1.0 - 1e-6))) continue;"),
    ], ("a_tick_without_a_level_before_it_counts_however_short",)),
    "a_pickup_is_negative_trash": (LANE, [
        ("added->quantity += change > 0.0 ? change : 0.0;", "added->quantity += change;"),
    ], ("a_pickup_is_collected_and_not_negative_trash", "trash_that_comes_and_goes_counts_both_ways")),
    "a_pickup_goes_unseen": (LANE, [
        ("taken->quantity += change < 0.0 ? -change : 0.0;", ""),
    ], ("a_pickup_is_collected_and_not_negative_trash", "trash_that_comes_and_goes_counts_both_ways")),
    "a_rate_is_per_tick": (LANE, [
        ("    added->weight += weight;\n", "    added->weight += 1.0;\n"),
    ], ("trash_generated_is_what_came_in_per_workday", "a_rate_is_per_workday_whatever_the_day")),
    "every_store_is_a_container": (FAMILY, [
        ("if (At<int>(record, PF_S_KIND) != PF_S_KIND_REFUSE) continue;", ""),
    ], ("every_container_counts_and_nothing_else",)),
    "a_container_taken_down_counts": (FAMILY, [
        ("            if (size < PF_CONTAINER_NONE) continue;\n", ""),
    ], ("a_stand_is_full_when_every_container_is",)),
    "full_is_more_than_full": (FAMILY, [
        ("if (fill >= 1.0f) ++found.full;", "if (fill > 1.0f) ++found.full;"),
    ], ("full_is_full_to_the_last_kilogram", "one_full_container_is_not_a_full_stand")),
    "nearly_full_is_full": (FAMILY, [
        ("if (fill >= 1.0f) ++found.full;", "if (fill >= 0.999f) ++found.full;"),
    ], ("full_is_full_to_the_last_kilogram",)),
    "one_container_fills_the_stand": (FAMILY, [
        ("containers.full == containers.count ? 1.0", "containers.full ? 1.0"),
    ], ("one_full_container_is_not_a_full_stand", "a_stand_is_full_when_every_container_is",
        "a_stand_says_first_that_it_overflows")),
    "one_container_is_several": (FAMILY, [
        ("if (containers.count > 1) Measure(", "Measure("),
    ], ("full_is_full_to_the_last_kilogram", "a_small_stand_has_its_size_and_one_container")),
    "a_wild_container_is_empty": (FAMILY, [
        ("if (!ReadContainers(building, &containers)) return LANE_UNREADABLE;",
         "if (!ReadContainers(building, &containers)) memset(&containers, 0, sizeof(containers));"),
    ], ("a_wild_container_costs_a_stand_its_day",)),
    "a_size_is_a_whole_number": (RENDER, [
        ("(lane->fine && most != floor(most) ? FineNumber(most) : TextNumber(most, 0)).text", "TextNumber(most, 0).text"),
    ], ("a_small_stand_has_its_size_and_one_container",)),
    "overflow_comes_last": (RENDER, [
        ("    if (all || values[STAND_SOME_FULL].quantity > 0.0f)\n", "    if (false)\n"),
    ], ("a_stand_says_first_that_it_overflows",)),
    # --- live parked vehicles
    "no_truck_name": (FAMILY, [
        ("if (!trains && load.laden) NoteStuck(vehicle, load.good, load.amount);", ""),
    ], ("road_names_are_custom_then_localized_then_definition",)),
    "no_pooled_wagon_name": (FAMILY, [
        ("if (load.laden) NoteStuck(wagon, load.good, load.amount);", ""),
    ], ("only_pooled_wagons_are_named",)),
    "no_collector_name": (FAMILY, [
        ("if (here && hold.waste) NoteStuck(vehicle, hold.good, hold.wasteLoad, hold.mixed);", ""),
    ], ("technical_names_waste_and_sewage_not_water",)),
    "duplicate_vehicles_fill_the_list": (FAMILY, [
        ("if (g_seenVehicles[i] == vehicle) return;", "(void)0;"),
    ], ("only_eight_distinct_parked_vehicles_and_only_what_fits",)),
    "vehicle_names_survive_a_load": (FAMILY, [
        ("if (now == g_published->loadState)", "if (true)"),
    ], ("stuck_names_do_not_cross_a_load",)),
    "a_bad_vehicle_leaves_a_partial_list": (FAMILY, [
        ("if (outcome == LANE_SAMPLED && office && (office->count || office->emptyCount))", "if (office && (office->count || office->emptyCount))"),
    ], ("no_partial_list_from_a_bad_vehicle",)),
    "cargo_remains_after_unloading": (FAMILY, [
        ("    PublishStuck(true);", "    if (g_writing->count) PublishStuck(true);"),
    ], ("the_parked_list_clears_after_unloading",)),
    "the_parked_tooltip_omits_the_names": (RENDER, [
        ("    StuckTooltip(family, building);", ""),
    ], ("live_parked_tooltips_name_the_truck_wagon_and_collector",)),
    # --- technical services
    "every_sort_is_weighed_alone": (FAMILY, [
        ("            found.load += carried;\n", "            if (carried >= PF_CARGO_NONE) found.load += carried;\n"),
    ], ("a_mixed_load_is_weighed_as_one",)),
    "a_plough_should_carry_something": (FAMILY, [
        ("if (!here && hold.any) ++carriers;", "if (!here) ++carriers;"),
    ], ("a_mixed_load_is_weighed_as_one", "ploughs_carry_nothing_and_break_nothing")),
    "gravel_is_a_load": (FAMILY, [
        ("if (kind != PF_S_KIND_WATER && kind != PF_S_KIND_SEWAGE && kind != PF_S_KIND_REFUSE) continue;",
         "if (kind == PF_VT_KIND_NONE) continue;"),
    ], ("a_mixed_load_is_weighed_as_one", "stuck_trucks_hold_sewage_or_waste")),
    "a_water_truck_is_stuck": (FAMILY, [
        ("const bool waste = kind != PF_S_KIND_WATER;", "const bool waste = true;"),
    ], ("stuck_trucks_hold_sewage_or_waste",)),
    "a_trailer_holds_nothing": (FAMILY, [
        ("        return false;\n    for (int i = -1; i < count; ++i)\n    {\n        const void* unit",
         "        return false;\n    for (int i = -1; i < 0; ++i)\n    {\n        const void* unit"),
    ], ("stuck_trucks_hold_sewage_or_waste",)),
    "crumbs_are_waste": (FAMILY, [
        ("if (here && hold.wasteLoad >= PF_CARGO_NONE) ++parked;", "if (here && hold.wasteLoad > 0.0) ++parked;"),
    ], ("stuck_trucks_hold_sewage_or_waste",)),
    "a_visiting_truck_works_here": (FAMILY, [
        ("            if (At<const void*>(vehicle, PF_V_HOME) != building) continue;\n", ""),
    ], ("technical_vehicles_out_of_all_it_has",)),
    "a_trailer_is_a_truck": (FAMILY, [
        ("            if (At<const void*>(vehicle, PF_V_PARENT)) continue; // its trailers are looked at with it\n", ""),
    ], ("technical_vehicles_out_of_all_it_has", "stuck_trucks_hold_sewage_or_waste")),
    "stuck_trucks_come_last": (RENDER, [
        ("    if (parked->quantity >= 0.05f)\n", "    if (false)\n"),
    ], ("technical_services_say_first_what_is_stuck",)),
    "a_lane_without_a_tooltip": (RENDER, [
        ("    { TT_TRASH_COLLECTED, STATS_TEXT_STAND_TOOLTIP_COLLECTED },\n", ""),
    ], ("stands_and_technical_services_have_tooltips",)),
    "tooltips_go_under_the_text": (RENDER, [
        ("        TooltipTopLayerBarrier(window, domain);\n", ""),
    ], ("every_family_puts_its_tooltip_on_top",)),
    "all_tooltips_are_of_the_power_plant": (RENDER, [
        ("    const int domain = TT_DOMAIN_POWER + family;\n", "    const int domain = TT_DOMAIN_POWER;\n"),
    ], ("every_family_puts_its_tooltip_on_top",)),
    # --- how full a load is
    "four_fifths_are_full": (FAMILY, [
        ("(float)load->fill >= PF_FULL_LOAD_THRESHOLD ?", "(float)load->fill >= 0.8f ?"),
    ], ("eighty_five_percent_is_where_a_full_load_begins", "a_load_is_that_of_the_whole_consist")),
    "the_line_itself_is_not_full": (FAMILY, [
        ("(float)load->fill >= PF_FULL_LOAD_THRESHOLD ?", "(float)load->fill > PF_FULL_LOAD_THRESHOLD ?"),
    ], ("eighty_five_percent_is_where_a_full_load_begins",)),
    "an_empty_vehicle_has_no_band": (FAMILY, [
        ("else if (!good) load->band = LOAD_EMPTY;", "else if (!good) load->band = LOAD_UNKNOWN;"),
    ], ("eighty_five_percent_is_where_a_full_load_begins", "haulers_run_full_part_loaded_or_empty",
        "the_loads_are_said_in_the_lane_and_over_it")),
    "an_empty_refuse_truck_is_an_empty_load": (FAMILY, [
        ("if (kind == PF_S_KIND_REFUSE) refuse = true;", ""),
    ], ("what_cannot_be_told_has_no_band",)),
    "the_known_part_of_the_room_is_all_of_it": (FAMILY, [("else roomless = true;", "")],
        ("a_consist_of_partly_known_room_has_no_band",)),
    "no_known_room_is_an_empty_load": (FAMILY, [
        ("if (unknown || !holds || roomless ||", "if (unknown ||"),
    ], ("what_cannot_be_told_has_no_band", "a_consist_of_partly_known_room_has_no_band")),
    "unknown_seats_cost_the_office_its_day": (FAMILY, [
        ("places > PEOPLE_LIMIT) continue;", "places > PEOPLE_LIMIT) return false;"),
    ], ("a_bus_of_unknown_seats_costs_only_itself",)),
    "no_type_is_an_empty_load": (FAMILY, [
        ("if (unknown || !holds || roomless ||", "if (roomless ||"),
    ], ("what_cannot_be_told_has_no_band",)),
    "two_goods_are_a_part_load": (FAMILY, [
        ("if (unknown || !holds || roomless ||", "if ((unknown && !good) || !holds || roomless ||"),
        (" || (good && load->fill < 0.0)) load->band = LOAD_UNKNOWN;", ") load->band = LOAD_UNKNOWN;"),
    ], ("what_cannot_be_told_has_no_band",)),
    "a_flatbed_with_an_excavator_is_empty": (FAMILY, [
        ("if (At<const void*>(unit, PF_V_CARRIED_BEGIN) != At<const void*>(unit, PF_V_CARRIED_END)) other = true;", ""),
    ], ("what_cannot_be_told_has_no_band", "haulers_are_what_has_room_for_material")),
    # --- construction offices
    "a_visitor_builds_here": (FAMILY, [
        ("            if (At<const void*>(member, PF_V_HOME) != office) continue;\n", ""),
    ], ("a_construction_office_counts_its_own_vehicles",)),
    "a_trailer_is_a_hauler_of_its_own": (FAMILY, [
        ("if (!member || At<const void*>(member, PF_V_PARENT)) continue;", "if (!member) continue;"),
    ], ("a_construction_office_counts_its_own_vehicles", "haulers_are_what_has_room_for_material")),
    "a_bus_hauls_material": (FAMILY, [
        (" && kind != PF_S_KIND_PEOPLE; }", "; }"),
    ], ("haulers_are_what_has_room_for_material", "a_bus_is_as_full_as_its_seats_are_taken")),
    "refuse_is_material": (FAMILY, [("load->hauler = holds && !refuse;", "load->hauler = holds;")],
        ("what_an_office_has_not_is_nothing_of_nothing",)),
    "a_snow_plough_builds": (FAMILY, [
        ("case PF_SKILL_ROLLING: *mechanism = true;", "case PF_SKILL_ROLLING: default: *mechanism = true;"),
    ], ("mechanisms_are_told_by_their_skill",)),
    "what_is_carried_is_out": (FAMILY, [("carrier ? carrier : member", "member")],
        ("a_mechanism_is_where_its_flatbed_is",)),
    "a_bus_at_home_counts": (FAMILY, [
        ("else if (out) { found.riders += riders;", "else { found.riders += riders;"),
    ], ("a_bus_is_as_full_as_its_seats_are_taken", "no_bus_out_is_no_share")),
    "people_stand_in_a_bus": (FAMILY, [("if (*riders > *seats) *riders = *seats;", "")],
        ("a_bus_is_as_full_as_its_seats_are_taken",)),
    "half_a_seat_is_a_seat": (FAMILY, [("*seats += floor(places);", "*seats += places;")],
        ("a_bus_is_as_full_as_its_seats_are_taken",)),
    "corrupt_skills_are_none": (FAMILY, [
        ("SKILL_LIMIT, &skills, &count, false))\n        return false;",
         "SKILL_LIMIT, &skills, &count, false))\n        return true;"),
    ], ("a_wild_vehicle_costs_a_construction_office_its_day",)),
    "the_rail_office_is_a_construction_office": (FAMILY, [
        ("case PF_CONSTRUCTION: return", "case PF_CONSTRUCTION: case 28: return"),
    ], ("rail_and_demolition_offices_are_left_alone", "only_the_families_of_the_hook_are_drawn_by_it",
        "the_lanes_check_themselves")),
    "none_of_none_is_none": (RENDER, [
        ("        if (lane->ofSome && !(capacity > 0.0)) days = 0; // none of them out of none\n", ""),
    ], ("no_buses_and_no_mechanisms_are_no_zero",)),
    "every_office_has_mechanisms": (RENDER, [
        ("    lane = LaneHasCapacity(panel->history, CONSTRUCTION_MECHANISMS_OUT)\n", "    lane = true\n"),
    ], ("no_buses_and_no_mechanisms_are_no_zero",)),
    "every_office_has_buses": (RENDER, [
        ("    UtilityLane* lane = LaneHasCapacity(panel->history, metric)\n", "    UtilityLane* lane = true\n"),
    ], ("no_buses_and_no_mechanisms_are_no_zero",)),
    "a_closed_office_keeps_its_loads_to_itself": (RENDER, [("    panel.more = loads;\n", "")],
        ("a_closed_office_says_how_full_its_vehicles_were",)),
    "nobody_out_is_everybody_empty": (RENDER, [
        (" || !(full->capacity > 0.0f) || !(part->capacity > 0.0f)) return;", ") return;"),
    ], ("a_closed_office_says_how_full_its_vehicles_were",)),
    "tooltip_drops_bad_word": (RENDER, [
        ("                scan = s + 1;", "                return 0;"),
    ], ("wrap_skips_lone_high_between_spaces", "wrap_advances_past_lone_high_after_cjk")),
    "tooltip_discards_intact_pair": (RENDER, [
        ("(text[s + 1] < 0xDC00 || text[s + 1] > 0xDFFF)", "true"),
    ], ("wrap_keeps_whole_emoji_after_cjk",)),
    "panel_button_depends_on_title": (RENDER, [
        ("    PanelHeading(font, x, y - dpi, room, dpi * 24, dpi, title);",
         "    float textLeft = PanelHeading(font, x, y - dpi, room, dpi * 24, dpi, title);"),
        ("PanelExpanderX(x, dpi),\n                                             y + dpi * 11.0f",
         "PanelExpanderX(textLeft, dpi),\n                                             y + dpi * 11.0f"),
    ], ("history_buttons_share_the_factory_margin",)),
    "compact_output_is_underlined": (RENDER, [
        ("PanelLabel(font, chartX, chartY, plotWidth, dpi * 25, dpi, PANEL_LABEL_COLOUR,",
         "PanelHeading(font, chartX, chartY, plotWidth, dpi * 25, dpi,"),
    ], ("compact_output_has_no_rule",)),
    "water_counts_as_stock": (RENDER, [(' && _stricmp(input.name, "water") != 0', '')],
        ("water_replaces_empty_stock_lane",)),
    "water_ignores_period": (RENDER, [
        ("DrawFactoryWaterHistory(filteredFrames, filteredCount, font,",
         "DrawFactoryWaterHistory(fullFrames, fullCount, font,"),
    ], ("water_uses_the_selected_dates",)),
    "water_in_compact_view": (RENDER, [
        ("    if (state->expanded)\n", "    if (true)\n"),
    ], ("compact_factory_has_no_water",)),
    "factory_water_without_point": (RENDER, [
        ('TooltipHitPoint(points, count, left, plotY, width, height, dpi, L"%", SPARK_PRECISION);', ''),
    ], ("factory_water_hover_by_date", "dry_tank_is_not_zero_quality")),
    "dry_factory_shows_water": (RENDER, [("if (!measured) return 0.0f;", "")],
        ("no_water_graph_without_observations",)),
    "water_graph_beyond_scrollbar": (RENDER, [("lane * dpi * 270.0f", "lane * dpi * 480.0f")],
        ("factory_water_fits_mode_two",)),
    "factory_spark_has_only_prose": (RENDER, [
        ("TooltipHitPoint(days, count, plotX, plotY, plotWidth, plotHeight, dpi,\n"
         "                            DailyFlowUnit(factory->primaryOutputUnit), SPARK_PRECISION);", "(void)0;"),
    ], ("factory_spark_tracks_the_primary_output_by_date", "factory_spark_uses_the_returned_bins_and_product_coverage")),
    "sparks_space_dates_by_array_index": (RENDER, [
        ("float at = x + width * (float)(ordinal - first) / (float)span;",
         "float at = x + width * (float)i / (float)(count - 1);"),
    ], ("factory_spark_tracks_the_primary_output_by_date", "factory_live_fallback_tracks_the_same_point")),
    "factory_live_fallback_loses_units": (RENDER, [
        ("DailyFlowUnit(unitKind), SPARK_PRECISION);", "L\"\", SPARK_PRECISION);"),
    ], ("factory_live_fallback_tracks_the_same_point",)),
    "factory_spark_bins_the_whole_archive": (RENDER, [
        ("HistoryBinningPlanRange(durableStartOrdinal, durableEndOrdinal, request->startOrdinal,",
         "HistoryBinningPlanRange(durableStartOrdinal, durableEndOrdinal, -1,"),
    ], ("factory_spark_uses_the_returned_bins_and_product_coverage",)),
    "heat_spark_has_only_prose": (RENDER, [
        ("TooltipHitPoint(g_utilitySeriesScratch[0], allCount, plotX, plotY, plotWidth,\n"
         "                        dpi * 44.0f, dpi, lanes[0].unit, SPARK_PRECISION);", "(void)0;"),
    ], ("heat_spark_uses_the_entire_ring_before_refilling_the_lanes", "heat_spark_distinguishes_daily_values_from_gaps")),
    "heat_spark_bins_are_single_days": (RENDER, [
        ("if (allSpan) TooltipSetRange(panel.ring.width, panel.ring.first, panel.ring.last);", ""),
    ], ("heat_spark_uses_the_entire_ring_before_refilling_the_lanes",)),
    "every_point_has_the_latest_loads": (RENDER, [
        ("const int frame = hovered >= 0 ? hovered : newest;", "const int frame = count - 1;"),
    ], ("the_loads_are_said_in_the_lane_and_over_it",)),
    "the_box_does_not_say_the_loads": (RENDER, [
        ("            TooltipNote(lane->tooltipKey, SplitText(&splits[frame], STATS_TEXT_LOAD_SPLIT, split));\n",
         "            (void)0;\n"),
    ], ("the_loads_are_said_in_the_lane_and_over_it",)),
    # --- train offices
    "a_small_order_fills_a_train": (FAMILY, [
        ("if (!ReadLoad(vehicle, trains, &load)) return false;", "if (!ReadLoad(vehicle, false, &load)) return false;"),
    ], ("a_train_is_as_full_as_all_of_its_wagons", "trains_run_full_part_loaded_or_empty",
        "a_train_office_says_it_of_trains_and_wagons")),
    "a_train_is_its_engine": (FAMILY, [
        ("        for (int i = -1; i < count; ++i)\n", "        for (int i = -1; i < 0; ++i)\n"),
    ], ("a_train_is_as_full_as_all_of_its_wagons", "a_train_trip_from_the_office_and_back_is_a_ticket")),
    "cargo_at_home_is_in_the_engine": (FAMILY, [
        ("    if (trains && !ReadYard(building, &yard)) return LANE_UNREADABLE;\n", ""),
    ], ("cargo_is_found_in_the_wagons_of_the_yard", "a_yard_with_every_wagon_out_has_none_of_none",
        "an_office_says_first_what_stops_it")),
    "a_wild_yard_is_an_empty_one": (FAMILY, [
        ("    if (trains && !ReadYard(building, &yard)) return LANE_UNREADABLE;\n", "    if (trains) ReadYard(building, &yard);\n"),
    ], ("a_wild_yard_costs_a_train_office_its_day",)),
    "a_wagon_of_a_train_is_in_the_yard": (FAMILY, [
        ("if (!wagon || At<const void*>(wagon, PF_V_PARENT)) continue;", "if (!wagon) continue;"),
    ], ("cargo_is_found_in_the_wagons_of_the_yard",)),
    "whatever_is_parked_is_a_wagon": (FAMILY, [
        ("if (!type || At<int>(type, PF_VT_CLASS) != PF_VT_CLASS_WAGON) continue;", ""),
    ], ("cargo_is_found_in_the_wagons_of_the_yard",)),
    "whatever_is_in_the_list_is_a_train": (FAMILY, [
        ("            if (trains && !IsLocomotive(vehicle)) continue;\n", ""),
    ], ("trains_out_are_engines_not_standing_at_home",)),
    "the_train_office_is_left_alone": (FAMILY, [
        ("    case PF_RAIL_DISTRIBUTION: return PANEL_FAMILY_RAIL_OFFICE;\n", ""),
    ], ("trains_out_are_engines_not_standing_at_home", "only_the_families_of_the_hook_are_drawn_by_it",
        "the_lanes_check_themselves")),
    "trains_are_vehicles": (RENDER, [
        ("else if (family == PANEL_FAMILY_RAIL_OFFICE) OfficeLanes(&source, true);",
         "else if (family == PANEL_FAMILY_RAIL_OFFICE) OfficeLanes(&source, false);"),
    ], ("a_train_office_says_it_of_trains_and_wagons",)),
    # --- job tickets
    "nearly_full_trips_are_full": (JOBS, [
        ("(float)trip->fill >= PF_FULL_LOAD_THRESHOLD ?", "trip->fill > 0.84 ?"),
    ], EACH("full_and_part_{}_trips_are_told_apart")),
    "all_that_was_loaded_was_delivered": (JOBS, [
        ("const double delivered = trip->peak - trip->last;", "const double delivered = trip->peak;"),
    ], EACH("only_what_a_{}_unloaded_was_delivered", "a_{}_that_comes_home_laden_delivered_nothing")),
    "the_way_out_is_the_whole_trip": (JOBS, [
        ("    trip->workdays += g_context", "    if (!load.laden) trip->workdays += g_context"),
    ], EACH("a_{}_trip_from_the_office_and_back_is_a_ticket")),
    "source_still_splits_jobs": (JOBS, [
        ("    if (slot < 0) slot = ClaimTicket(annex, destination, good);",
         "    if (slot < 0 || annex->tickets[slot].sourceX != source->qx) slot = ClaimTicket(annex, destination, good);"),
    ], EACH("several_sources_make_one_{}_job", "legacy_{}_source_rows_fold_on_reload")),
    "archive_keeps_only_one_source_row": (JOBS, [
        ("if (annex) AddTrips((Annex*)annex,", "if (annex && FindTicket((Annex*)annex, &destination, good) < 0) AddTrips((Annex*)annex,"),
    ], EACH("legacy_{}_source_rows_fold_on_reload")),
    "all_rows_use_the_last_source": (JOBS, [
        ("source->definition, JOB_SEPARATOR, ticket->destName", "ticket->sourceName, JOB_SEPARATOR, ticket->destName"),
    ], EACH("legacy_{}_source_rows_fold_on_reload")),
    "each_change_is_a_new_source": (JOBS, [
        ("while (i < ticket->sourceCount && annex->sources[slot][i] != key)", "while (i < ticket->sourceCount)"),
    ], EACH("several_sources_make_one_{}_job", "revisiting_a_{}_source_changes_only_the_latest")),
    "every_destination_is_the_same": (JOBS, [
        ("if (ticket->destX == destination->qx && ticket->destZ == destination->qz &&", "if ("),
        ("            strcmp(ticket->destName, destination->definition) == 0) return i;", "            true) return i;"),
    ], EACH("each_destination_and_good_of_a_{}_has_its_own_ticket")),
    "every_good_is_the_same": (JOBS, [
        ("            strcmp(ticket->resourceName, good) == 0 &&\n", ""),
    ], EACH("each_destination_and_good_of_a_{}_has_its_own_ticket")),
    "a_job_ignores_renames": (WINDOW, [
        ("!strcmp(live, definition) && Dash::CustomName(building, out)", "false"),
    ], EACH("the_{}_panel_names_the_destination_and_counts_sources", "the_{}_dashboard_prefers_live_titles")),
    "an_unread_tick_is_overlooked": (JOBS, [("        if (!read) trip->phase = PHASE_LOST;\n", "")],
        EACH("a_{}_not_seen_all_the_way_is_no_trip")),
    "unwatched_time_is_overlooked": (JOBS, [
        ("    if (g_context.elapsedWeight != 0.0) ForgetVehicles(true);\n", ""),
    ], EACH("a_{}_not_seen_all_the_way_is_no_trip", "a_sold_{}_takes_its_trip_with_it")),
    "a_pause_ends_every_trip": (JOBS, [
        ("    if (g_context.elapsedWeight != 0.0) ForgetVehicles(true);\n", "    ForgetVehicles(true);\n"),
    ], EACH("a_pause_adds_no_time_to_a_{}_trip")),
    "a_trip_begins_when_it_is_seen": (JOBS, [
        ("    if (trip->phase == PHASE_LOST) return true;\n", "    if (trip->phase == PHASE_LOST) trip->phase = PHASE_HOME;\n"),
    ], EACH("a_{}_already_on_its_way_is_no_trip", "a_{}_not_seen_all_the_way_is_no_trip")),
    "the_first_good_is_the_cargo": (JOBS, [("    if (load.mixed || (load.laden &&", "    if ((load.laden &&")],
        EACH("a_{}_with_two_goods_is_on_no_ticket", "refuse_in_a_{}_is_on_no_ticket")),
    "a_second_good_is_the_first": (JOBS, [
        (" (load.laden && trip->good && trip->good != load.good) ||", ""),
    ], EACH("a_{}_with_two_goods_is_on_no_ticket")),
    "a_job_never_changes": (JOBS, [
        ("return elsewhere;\n", "return false;\n"),
    ], EACH("a_{}_sent_elsewhere_on_its_way_is_on_no_ticket")),
    "a_new_destination_matters_when_it_unloads": (JOBS, [
        ("((amount > 0.0 || amount < trip->last) && Sent", "(amount < trip->last && Sent"),
    ], EACH("a_{}_given_another_destination_is_on_no_ticket")),
    "a_source_is_what_it_was": (JOBS, [
        ("((!trip->good || amount > trip->last) && Sent", "(false && Sent"),
    ], EACH("a_{}_given_another_source_is_on_no_ticket")),
    "the_first_load_settles_the_source": (JOBS, [
        ("((!trip->good || amount > trip->last) && Sent", "(!trip->good && Sent"),
    ], EACH("a_{}_given_another_source_is_on_no_ticket")),
    "no_stops_are_other_stops": (JOBS, [
        ("    if (!ReadStops(vehicle, &buildings, &stops, &count)) return false;\n    static Place place;",
         "    if (!ReadStops(vehicle, &buildings, &stops, &count)) return true;\n    static Place place;"),
    ], EACH("a_pause_adds_no_time_to_a_{}_trip")),
    "leftovers_are_from_the_source": (JOBS, [
        (" || trip->peak - trip->carried < PF_CARGO_NONE)", ")"),
    ], EACH("what_a_{}_brought_along_is_not_from_the_source")),
    "a_tick_of_no_length_took_no_time": (JOBS, [("g_context.elapsedWeight : NAN;", "g_context.elapsedWeight : 0.0;")],
        EACH("a_{}_trip_of_unknown_length_has_no_time")),
    "unknown_room_is_full": (JOBS, [
        ("load.band == LOAD_PART ? load.fill : -1.0;", "load.band == LOAD_PART ? load.fill : 1.0;"),
    ], EACH("a_{}_trip_of_unknown_room_has_no_load", "{}_routes_of_unknown_loads_are_only_counted")),
    "tickets_are_not_written": (JOBS, [
        ("            !LanePushEvent(g_lane, office, &event)) break;\n", "            false) break;\n"),
    ], EACH("{}_tickets_come_back_with_the_save")),
    "a_new_day_is_begun_over_the_last": (JOBS, [
        ("    FlushDays(building); // before a trip that ends now begins the new day of its ticket\n", ""),
        ("        trip->seen = 1;\n    }\n}", "        trip->seen = 1;\n    }\n    FlushDays(building);\n}"),
    ], EACH("{}_tickets_come_back_with_the_save")),
    "a_day_without_a_trip_is_not_over": (JOBS, [
        ("        sample.values[0] = { (double)count, 0.0, true };\n        sample.values[1] = { (double)out, (double)count, true };\n", ""),
    ], EACH("{}_trips_of_a_save_given_up_are_gone_for_good")),
    "events_are_not_read": (LANE, [
        ("            return *annex && lane->spec->annexRow(*annex, row);\n", "            return true;\n"),
    ], EACH("{}_tickets_come_back_with_the_save")),
    "tickets_that_are_off_link_no_save": (JOBS, [
        ("    return LaneAssociateSave(g_host, &kSpec,", "    return !g_enabled || LaneAssociateSave(g_host, &kSpec,"),
    ], EACH("nor_when_{}_tickets_were_off_meanwhile")),
    "the_tickets_of_the_last_save_are_told": (LANE, [
        (" || !source->annex || source->loadState != settled) continue;", " || !source->annex) continue;"),
    ], EACH("only_{}_offices_with_tickets_are_listed")),
    "a_new_office_inherits_tickets": (LANE, [
        ("    if (annex) memset(annex, 0, lane->spec->annexSize);\n", ""),
    ], EACH("a_{}_office_torn_down_at_first_sight_leaves_no_tickets")),
    "every_office_has_tickets": (JOBS, [("|| !office.ticketCount) continue;", ") continue;")],
        EACH("only_{}_offices_with_tickets_are_listed")),
    "the_newest_job_makes_room": (JOBS, [
        ("if (annex->tickets[i].lastDeliveredOrdinal < annex->tickets[slot].lastDeliveredOrdinal) slot = i;",
         "if (annex->tickets[i].lastDeliveredOrdinal > annex->tickets[slot].lastDeliveredOrdinal) slot = i;"),
    ], ("job_tickets_check_themselves",)),
    "the_fullest_route_is_the_least_full": (RENDER, [
        ("jobs[i]->avgLoadRatio < least->avgLoadRatio)) least", "jobs[i]->avgLoadRatio > least->avgLoadRatio)) least"),
    ], EACH("the_panel_says_which_{}_route_runs_least_full")),
    "routes_are_known_by_their_file": (RENDER, [
        ("if (definition && DefinitionLabel(definition, out, capacity) && out[0]) return;", ""),
    ], EACH("the_panel_says_which_{}_route_runs_least_full")),
    "names_are_never_cut": (RENDER, [("if (kept < 5 || PanelWidth(axisFont, line, dpi) <= room) break;", "break;")],
        EACH("a_long_name_leaves_the_{}_routes_on_one_row")),
    "routes_run_into_each_other": (RENDER, [('if (i) wcsncat_s(list, listCapacity, L"\\n", _TRUNCATE);', "")],
        EACH("its_tooltip_lists_the_{}_routes")),
    "the_idlest_route_comes_first": (RENDER, [
        ("jobs[at - 1]->tripsCount < office.tickets[i].tripsCount; --at)", "jobs[at - 1]->tripsCount > office.tickets[i].tripsCount; --at)"),
    ], EACH("its_tooltip_lists_the_{}_routes")),
    "no_route_is_ever_old": (RENDER, [
        ("if (pass || DoJobTicketIsRecent(", "if (true || DoJobTicketIsRecent("),
    ], EACH("old_{}_routes_make_room_for_new_ones")),
    # --- the button, and what it opens
    "a_button_for_no_window": (RENDER, [
        ("    if (DashboardState() != 1 || Interlocked", "    if (Interlocked"),
    ], EACH("without_a_dashboard_the_{}_panel_has_no_button")),
    "a_button_nobody_can_press": (RENDER, [
        ("    if (DashboardState() != 1 || InterlockedCompareExchange(&g_interactionEnabled, 0, 0) <= 0) return 0.0f;",
         "    if (DashboardState() != 1) return 0.0f;"),
    ], EACH("without_a_dashboard_the_{}_panel_has_no_button")),
    "the_button_is_an_ornament": (RENDER, [
        ("            DashboardOpenForBuilding(panel->building, DASHBOARD_TAB_LOGISTICS);\n", "            {}\n"),
    ], EACH("the_button_opens_the_tickets_of_the_{}_office")),
    "the_button_opens_any_list": (RENDER, [
        ("DashboardOpenForBuilding(panel->building, DASHBOARD_TAB_LOGISTICS);", "DashboardOpenForBuilding(NULL, DASHBOARD_TAB_ALERTS);"),
    ], EACH("the_button_opens_the_tickets_of_the_{}_office")),
    "only_the_middle_of_a_button_works": (RENDER, [
        ("    const int hits = 1 + (int)ceilf((width - dpi * 30.0f) / (dpi * 26.0f));", "    const int hits = 1;"),
    ], EACH("the_button_opens_the_tickets_of_the_{}_office")),
    "the_routes_run_under_the_button": (RENDER, [
        ("                     (button > 0.0f ? button + dpi * JOB_BUTTON_GAP : 0.0f), dpi,\n", "                     0.0f, dpi,\n"),
        ("words = button > 0.0f ? room - button - dpi * JOB_BUTTON_GAP : room;", "words = room;"),
    ], ("the_button_has_a_place_at_every_scale",)),
    "the_busiest_ticket_is_first": (RENDER, [
        ("    if (a->partTrips != b->partTrips) return a->partTrips > b->partTrips;\n", ""),
    ], EACH("{}_tickets_are_listed_with_their_figures")),
    "a_ticket_is_only_a_route": (RENDER, [
        ('    _snwprintf_s(out, capacity, _TRUNCATE, L"%ls\\t%ls\\n%ls\\n%ls", destination, numbers, from, hint);\n', '    _snwprintf_s(out, capacity, _TRUNCATE, L"%ls", destination);\n'),
    ], (*EACH("{}_tickets_are_listed_with_their_figures"), "tickets_fit_the_window_at_every_scale")),
    "an_office_without_tickets_has_an_empty_page": (RENDER, [
        ("    if (!count) return -1; // an office", "    if (!count) return 0; // an office"),
    ], EACH("the_{}_office_is_in_the_list_with_its_jobs")),
    "a_ticket_has_one_row_however_narrow": (WINDOW, [
        ("room < u * DB_ONE_ROW && rows > 1 ? 2 : 1", "false ? 2 : 1"),
    ], ("tickets_fit_the_window_at_every_scale",)),
    "the_words_run_into_the_figures": (WINDOW, [
        ("tickets && each == 1 ? room - metrics - 8 * u : room;", "room;"),
    ], ("tickets_fit_the_window_at_every_scale",)),
    "what_is_cut_is_not_told": (WINDOW, [("            *told = whole;\n", "")], ("tickets_fit_the_window_at_every_scale",)),
    "the_window_forgets_the_trains": (WINDOW, [
        ("!AddLane(PANEL_FAMILY_RAIL_OFFICE, AddOffice)", "false"),
    ], ("the_train_office_is_in_the_list_with_its_jobs",)),
    "tickets_that_are_off_are_shown": (RENDER, [
        ("    return g_statsRuntimeFeatures.doJobTickets && DoJob", "    return DoJob"),
    ],
        EACH("{}_routes_of_unknown_loads_are_only_counted")),
    "the_lane_knows_whose_tickets_they_are": (RENDER, [
        (" &&\n           g_settledLoad && g_settledLoad(&now) && now && office->loadState == now;", ";"),
    ], EACH("before_its_first_tick_a_load_shows_no_{}_tickets")),
    "any_settled_load_will_do": (RENDER, [
        (" && now && office->loadState == now;", ";"),
    ], EACH("before_its_first_tick_a_load_shows_no_{}_tickets")),
    # --- gaps, and who is who
    "a_gap_goes_unnoticed": (LANE, [
        ("if (TimePassed(lane)) OpenBucket(lane, known)->gap = 1;", ""),
    ], ("a_tick_that_could_not_be_read_spoils_that_day_only",)),
    "a_pause_is_a_gap": (LANE, [
        ("if (TimePassed(lane)) OpenBucket(lane, known)->gap = 1;", "OpenBucket(lane, known)->gap = 1;"),
    ], ("a_pause_spoils_nothing",)),
    "a_rebuild_is_ordinary_work": (FAMILY, [
        ("        return LANE_SUSPENDED;\n", "        (void)0;\n"),
    ], ("a_tick_that_could_not_be_read_spoils_that_day_only",)),
    "not_met_is_not_missed": (LANE, [
        ("if (series->bucketOpen && weight > 0.0) series->bucket.gap = 1;", ""),
    ], ("a_building_that_was_not_met_has_a_gap",)),
    "unreadable_is_demolished": (LANE, [
        ("        known->seen = 1;\n        known->missed = 0;\n", ""),
    ], ("unreadable_for_long_is_still_the_same_building",)),
    "a_new_building_inherits": (LANE, [
        ("if (!series || series->gone || series->building) return false;",
         "if (!series || series->building) return false;"),
    ], ("a_new_building_on_the_plot_starts_empty", "a_newcomer_that_is_not_run_takes_over_nothing")),
    "what_is_not_run_was_not_met": (LANE, [
        ("            if (BindSeeded(lane, seeded, building)) known = seeded;\n", ""),
    ], ("a_load_while_a_shop_is_not_run_keeps_its_chart", "and_after_the_next_load_too")),
    "a_demolition_at_first_sight_is_ignored": (LANE, [
        ("(outcome == LANE_SUSPENDED || (outcome == LANE_DEMOLISHED && sample->definition[0]))",
         "outcome == LANE_SUSPENDED"),
    ], ("torn_down_at_first_sight_is_gone_for_good", "nor_does_its_chart_return_with_the_next_load")),
    "what_is_torn_down_has_no_name": (FAMILY, [
        ("    if (At<unsigned char>(building, PF_B_DEMOLISHED)) return LANE_DEMOLISHED;\n",
         "    if (At<unsigned char>(building, PF_B_DEMOLISHED))\n"
         "    { memset(sample, 0, sizeof(*sample)); return LANE_DEMOLISHED; }\n"),
    ], ("torn_down_at_first_sight_is_gone_for_good", "nor_does_its_chart_return_with_the_next_load")),
    "a_demolition_takes_whoever_stands_there": (LANE, [
        ("if (!series || series->gone || series->building) return false;",
         "if (!series || series->gone) return false;"),
    ], ("and_nobody_who_stands_is_taken_for_it",)),
    "a_missed_first_tick_is_forgotten": (LANE, [
        ("            else if (weight > 0.0) series->closedOrdinal = -2;", "           "),
    ], ("a_day_whose_first_tick_was_missed_is_not_whole",)),
    "a_pause_at_midnight_is_a_gap": (LANE, [
        ("            else if (weight > 0.0) series->closedOrdinal = -2;",
         "            else series->closedOrdinal = -2;"),
    ], ("a_pause_at_midnight_spoils_nothing",)),
    "the_last_save_is_still_shown": (LANE, [
        ("!source->history || source->loadState != settled) continue;", "!source->history) continue;"),
    ], ("nothing_is_shown_without_a_settled_context",)),
    "memory_is_taken_before_the_id": (LANE, [
        # The slot keeps what it was given, so one of the two alone costs nothing.
        ("    if (series && !history && logicalId <= HISTORY_PERSISTENCE_MAX_LOGICAL_ID)\n",
         "    if (series && !history)\n"),
        ("        history = series->history = (LaneHistory*)calloc(", "        history = (LaneHistory*)calloc("),
    ], ("running_out_of_ids_costs_no_memory",)),
    "the_first_day_is_whole": (LANE, [
        ("bucket->gap = series->closedOrdinal + 1 != bucket->ordinal || lane->gapOrdinal == bucket->ordinal;",
         "bucket->gap = lane->gapOrdinal == bucket->ordinal;"),
    ], ("first_day_seen_is_not_a_whole_one", "skipped_and_unmeasured_time_is_a_gap")),
    "an_address_is_forever": (LANE, [
        ("    Series* series = FindByAddress(lane, building);\n    if (series) Retire(lane, series);\n", ""),
    ], ("another_type_at_the_address_is_another_building",)),
    "the_archive_is_not_read": (LANE, [
        ("        LaneAddDay(*history, &day);\n", ""),
    ], ("a_reload_brings_back_every_day_and_its_building", "a_copy_and_its_original_go_their_own_ways")),
    # --- the hook
    "any_code_will_do": (RENDER, [
        ("        memcmp(g_exeBase + P_WINDOW_ENDDRAW_CHECK, kWindowEndDraw, sizeof(kWindowEndDraw)) != 0 ||\n", ""),
    ], ("the_hook_is_refused_unless_every_byte_is_as_pinned",)),
    "the_draw_is_never_ended": (RENDER, [
        ("    (*(t_EndDraw*)(g_exeBase + P_PANEL2D_ENDDRAW_IAT))(panel2d);\n", ""),
    ], ("the_hooked_call_still_ends_the_draw_once",)),
    "the_draw_is_ended_first": (RENDER, [
        ("    DrawUniversalPanel(game, window);\n    (*(t_EndDraw*)(g_exeBase + P_PANEL2D_ENDDRAW_IAT))(panel2d);\n",
         "    (*(t_EndDraw*)(g_exeBase + P_PANEL2D_ENDDRAW_IAT))(panel2d);\n    DrawUniversalPanel(game, window);\n"),
    ], ("panels_are_drawn_before_the_batch_ends",)),
    "a_closing_window_is_drawn": (RENDER, [("|| *(window + W_CLOSING) ||", "||")], ("other_windows_are_left_alone",)),
    "a_vehicle_is_a_building": (RENDER, [
        (" || *(int*)(window + W_SUBJECT_KIND) != 0 ||", " ||"),
    ], ("other_windows_are_left_alone",)),
    "every_page_is_the_first": (RENDER, [
        ("        *(int*)(window + W_PAGE) != 0) return NULL;", "        false) return NULL;"),
    ], ("other_windows_are_left_alone",)),
    "a_building_site_is_finished": (RENDER, [
        ("!(*(float*)(building + B_COMPLETION) >= 1.0f) ||", ""),
    ], ("other_windows_are_left_alone",)),
    "a_rebuild_has_the_usual_panel": (RENDER, [
        ("        *(void**)(building + PF_B_REBUILD_JOB) || *(building + PF_B_INACTIVE) ||\n", ""),
    ], ("other_windows_are_left_alone",)),
    "builder_hooks_leave_no_mark": (RENDER, [
        ("|| !game || drawn == window ||", "|| !game ||"),
    ], ("no_window_is_drawn_twice",)),
    "the_hook_draws_every_family": (RENDER, [
        ("    return *family >= 0 && *family != PANEL_FAMILY_POWER ? building : NULL;",
         "    return *family >= 0 ? building : NULL;"),
        ("|| !game || drawn == window ||", "|| !game ||"),
    ], ("only_the_families_of_the_hook_are_drawn_by_it", "a_power_plant_is_drawn_once_by_the_factory_hook")),
    "the_hook_knows_no_offices": (RENDER, [
        ("    return *family >= 0 && *family != PANEL_FAMILY_POWER ? building : NULL;",
         "    return *family >= 0 && *family != PANEL_FAMILY_POWER && *family != PANEL_FAMILY_DISTRIBUTION ? building : NULL;"),
    ], ("only_the_families_of_the_hook_are_drawn_by_it", "one_family_off_leaves_the_others_on")),
    "the_hook_knows_no_trains": (RENDER, [
        ("    return *family >= 0 && *family != PANEL_FAMILY_POWER ? building : NULL;",
         "    return *family >= 0 && *family != PANEL_FAMILY_POWER && *family != PANEL_FAMILY_RAIL_OFFICE ? building : NULL;"),
    ], ("only_the_families_of_the_hook_are_drawn_by_it", "one_family_off_leaves_the_others_on")),
    "the_hook_knows_no_stands": (RENDER, [
        ("    return *family >= 0 && *family != PANEL_FAMILY_POWER ? building : NULL;",
         "    return *family >= 0 && *family != PANEL_FAMILY_POWER && *family != PANEL_FAMILY_TRASH_STANDS &&\n"
         "           *family != PANEL_FAMILY_TECHNICAL ? building : NULL;"),
    ], ("only_the_families_of_the_hook_are_drawn_by_it", "one_family_off_leaves_the_others_on")),
    "the_hook_knows_no_construction": (RENDER, [
        ("    return *family >= 0 && *family != PANEL_FAMILY_POWER ? building : NULL;",
         "    return *family >= 0 && *family != PANEL_FAMILY_POWER && *family != PANEL_FAMILY_CONSTRUCTION ? building : NULL;"),
    ], ("only_the_families_of_the_hook_are_drawn_by_it", "one_family_off_leaves_the_others_on")),
    "a_switch_is_ignored": (RENDER, [
        ("    if (building && PanelFamilyLane(family))\n", "    if (building)\n"),
    ], ("one_family_off_leaves_the_others_on",)),
    "a_faulty_hook_tries_again": (RENDER, [
        ('        g_host->log("stats PANELS universal hook stood down after a fault");\n'
         "        InterlockedExchange(&g_universalHook, -1);\n", ""),
    ], ("a_fault_stands_the_hook_down_and_the_game_goes_on",)),
    "power_looks_before_it_is_guarded": (RENDER, [
        ("    if (PanelFamilyLane(PANEL_FAMILY_POWER)) DrawFamilyGuarded(game, window, PANEL_FAMILY_POWER, NULL, 0);\n",
         "    int type = 0;\n"
         "    unsigned char* building = WindowBuilding(window, PF_POWER_PLANT, PF_POWER_PLANT, &type);\n"
         "    if (building) DrawFamilyGuarded(game, window, PANEL_FAMILY_POWER, building, type);\n"),
    ], ("a_power_window_that_faults_costs_only_its_family",)),
    # --- the panels
    "three_decimals_are_enough": (RENDER, [
        ("value < unit && decimals < 5;", "value < unit && decimals < 3;"),
    ], ("a_reactor_at_part_load_burns_something", "its_chart_says_how_much",
        "only_nothing_reads_as_nothing")),
    "the_best_day_sets_the_decimals": (RENDER, [
        ("lane->fine ? FineNumber(latest) : TextNumber(latest, 1);",
         "TextNumber(latest, !lane->fine || maximum >= 1.0 ? 1 : maximum >= 0.1 ? 2 : 3);"),
    ], ("its_chart_says_how_much",)),
    "months_are_drawn_from_bins": (RENDER, [
        ("        span = !(count > 0 && end >= start &&\n", "        span = !(false &&\n"),
    ], tuple(f"{house}_last_month_of_{days}_days" for house in HOUSES for days in ARCHIVES) +
       tuple(f"shop_july_of_{days}_days_has_nothing_of_june" for days in ARCHIVES)),
    "bins_pass_for_the_selection": (RENDER, [
        ("    if (first >= start && last <= end) return false;\n", "    return false;\n"),
    ], tuple(f"{house}_old_month_of_{days}_days_says_what_it_covers" for house in HOUSES for days in ARCHIVES)),
    "a_share_is_always_exact": (RENDER, [
        ('approximate && share > 0.0 && share < 1.0 ? L"~" : L""', 'L""'),
    ], tuple(f"shop_old_month_of_{days}_days_says_what_it_covers" for days in ARCHIVES)),
    "merged_bins_forget_their_days": (LANE, [
        ("            target->values[i].days += source.values[i].days;\n", ""),
    ], ("the_lanes_check_themselves",)),
    # Dossier labels, current office detail and exact graph points.
    "dossier_labels_are_flush_left": (RENDER, [
        ("center ? x + (width - w) * 0.5f : x;", "x;"),
    ], ("mode_two_dossier_is_centered",)),
    "dossier_labels_touch_the_top": (RENDER, [
        ("y + (height - h) * 0.5f, colour, text);", "y, colour, text);"),
    ], ("mode_two_dossier_is_centered",)),
    "dossier_overfull_bar_uses_the_caption": (RENDER, [
        ("FillIndicator(x, graphY, graphHeight, dpi, latest / most);", "FillIndicator(x, graphY, graphHeight, dpi, latest);"),
    ], ("the_office_fill_bar_tracks_vehicles",)),
    "dossier_keeps_only_the_first_word_fragment": (RENDER, [
        ("s = scan + lo;", "while (text[s] && text[s] != L' ') ++s;"),
    ], ("unbroken_names_survive_hover",)),
    "dossier_forgets_the_names": (RENDER, [
        ("if (office) EmptyTargetsTooltip(family, building);", ""),
    ], ("both_offices_name_their_empty_destinations",)),
    "dossier_blames_traffic_without_supply": (RENDER, [
        ("if (stock) wcsncpy_s(list,", "if (true) wcsncpy_s(list,"),
    ], ("only_stocked_sources_suggest_more_vehicles",)),
    "dossier_skips_the_empty_share": (RENDER, [
        ("if (hovered >= 0 && gone > 0.0 && shares[hovered].present)", "if (false)"),
    ], ("the_secondary_curve_names_the_same_day",)),
    "dossier_points_round_like_captions": (RENDER, [
        ("wcstod(precise, NULL) == wcstod(normal.text, NULL)", "true"),
    ], ("shares_are_of_what_there_was", "the_loads_are_said_in_the_lane_and_over_it")),
    # --- the window as the game makes it
    "a_frame_begins_at_its_middle": (RENDER, [
        ("    *left = centre - width * 0.5f;\n    *right = centre + width * 0.5f;\n",
         "    *left = centre;\n    *right = centre + width;\n"),
    ], ("every_tooltip_is_inside_the_frame", "every_text_ends_before_the_scrollbar",
        "every_domain_keeps_its_tooltip_in_sight")),
    "the_screen_has_no_right_edge": (RENDER, [
        ("screenWidth < 16384.0f && panelRight > screenWidth)", "false)"),
    ], ("every_tooltip_is_on_the_screen", "every_domain_keeps_its_tooltip_in_sight")),
    "the_screen_has_no_left_edge": (RENDER, [
        ("    if (panelLeft < 0.0f) panelLeft = 0.0f;\n", ""),
    ], ("every_domain_keeps_its_tooltip_in_sight",)),
    "there_is_no_scrollbar": (RENDER, [
        ("right - dpi * 46.0f - x;", "right - x;"),
    ], ("every_text_ends_before_the_scrollbar",)),
    "captions_are_as_long_as_they_are": (RENDER, [
        ("    return width <= room ? font : axisFont;\n", "    return font;\n"),
        # The long custom title goes through PanelLabel now, not CaptionFont.
        ("    if (w > width)\n    {\n        font = AxisFontOr(font);", "    if (false)\n    {\n        font = AxisFontOr(font);"),
        ("    wchar_t clipped[320];\n    if (w > width)", "    wchar_t clipped[320];\n    if (false)"),
    ], ("every_text_ends_before_the_scrollbar", "a_long_caption_is_in_smaller_letters")),
    "summaries_have_one_row": (RENDER, [
        ("if (PanelWidth(axisFont, text, dpi) > room)", "if (false)"),
    ], ("every_text_ends_before_the_scrollbar", "a_long_summary_takes_two_rows")),
    "letters_are_narrow_when_nobody_can_ask": (RENDER, [
        ("const float size = floorf(22.0f * dpi + 0.5f);", "const float size = 11.0f * dpi;"),
    ], ("every_tooltip_is_inside_the_frame", "every_domain_keeps_its_tooltip_in_sight")),
    "three_shares_are_rounded_alone": (RENDER, [
        ("    for (; left > 0 && total > 0.0; --left)\n", "    for (; false; --left)\n"),
    ], ("the_shares_of_a_split_make_a_hundred",)),
    "tall_panels_are_cut_off": (RENDER, [
        ("    panel.maximumGrowth = maximumGrowth;\n", ""),
    ], ("every_lane_fits_at_every_scale",)),
}


class Wave3(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._directory = tempfile.TemporaryDirectory(prefix="wave3-", ignore_cleanup_errors=True)
        cls.addClassCleanup(cls._directory.cleanup)
        cls.workspace = pathlib.Path(cls._directory.name)
        cls.toolchain = native_toolchain.find(cls.workspace)
        if cls.toolchain is None:
            raise unittest.SkipTest("needs MSVC on Windows, or zig and wine on Linux")
        cls.addClassCleanup(cls.toolchain.close)
        cls.workers = max(1, min(8, (os.cpu_count() or 2) - 1))
        (cls.workspace / "host" / "plugins").mkdir(parents=True)
        shutil.copyfile(ROOT / "stats_strings.ini",
                        cls.workspace / "host" / "plugins" / "stats_strings.ini")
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
        executable = directory / "wave3_harness.exe"
        self.toolchain.link([replacements.get(source, self.object(source))
                             for source in (HARNESS, *SOURCES)], executable)
        completed = self.toolchain.run(executable, self.workspace / "host", language,
                                       directory / "archives")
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
        if source in (RENDER, WINDOW):
            shutil.copyfile(ROOT / HARNESS, directory / HARNESS)
            compiled = HARNESS
        (directory / source).write_text(text, encoding="utf-8", newline="\n")
        output = directory / self.object(compiled).name
        self.toolchain.compile(directory / compiled, output, ROOT)
        return {compiled: output}

    def test_connected_factory_input(self):
        # The sampler is static inside stats.cpp. Reuse the panel objects but
        # replace the panel harness with a host that includes stats.cpp instead.
        from test_compiled_selftests import HARNESS_SOURCES
        extra = [s for s in HARNESS_SOURCES if s not in SOURCES]
        with concurrent.futures.ThreadPoolExecutor(self.workers) as pool:
            list(pool.map(lambda s: self.toolchain.compile(ROOT / s, self.object(s), ROOT), extra))
        harness = "connected_stock_harness.cpp"
        original = (ROOT / "stats.cpp").read_text(encoding="utf-8")
        anchor = "        sample->inputStock[recipe] += supply.quantity;"
        self.assertEqual(original.count(anchor), 1)
        guard = "        if (matches[recipe] > 1) { sample->stockObserved[recipe] = 0; continue; }"
        self.assertEqual(original.count(guard), 1)
        for folder, code, expected, ambiguous in (
                ("linked", original, 1, 1), ("unlinked", original.replace(anchor, ""), 0, 1),
                ("ambiguous", original.replace(guard, ""), 1, 0)):
            directory = self.workspace / folder
            directory.mkdir()
            shutil.copyfile(ROOT / harness, directory / harness)
            (directory / "stats.cpp").write_text(code, encoding="utf-8")
            self.toolchain.compile(directory / harness, self.object(harness), ROOT)
            exe = directory / "supply.exe"
            self.toolchain.link([self.object(s) for s in (harness, *HARNESS_SOURCES)], exe)
            done = self.toolchain.run(exe)
            self.assertIn(f"CHECK fabric_prevents_false_shortage={expected}", done.stdout)
            self.assertIn(f"CHECK ambiguous_stock_stays_unknown={ambiguous}", done.stdout)
            self.assertEqual(done.returncode, 1 - (expected and ambiguous), done.stdout + done.stderr)

    def test_every_claim_holds(self):
        completed, checks = self.run_harness("fixed", {}, "en")
        detail = f"\n{completed.stdout}\n{completed.stderr}"
        named = {claim for _, _, claims in MUTATIONS.values() for claim in claims}
        self.assertLessEqual(named, set(checks), f"the harness no longer reports a claim{detail}")
        self.assertEqual([], sorted(name for name, value in checks.items() if not value), detail)
        self.assertEqual(0, completed.returncode, detail)

    def test_translated_panels_fit(self):
        completed, checks = self.run_harness("translated", {}, "ru")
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
                    self.assertEqual(0, checks.get(claim),
                                     f"{claim} still passes with the code backed out{detail}")


class Widths(unittest.TestCase):
    """The words of the table against the room there is, in the units of the game's own font file."""

    ROOM = 561.5  # at DPI 1, from the first letter to a little before the scrollbar
    BASIS = (("latest_complete_day",), ("latest_average", "4"), ("latest_average", "64"))
    # Longer figures than these are for a smaller font or a second row; see Layout in the harness.
    LANES = (
        ("heat_generated", "1234.5", "gj_per_workday"), ("fuel_consumed", "123.4", "tonnes_per_workday"),
        ("fuel_consumed", "0.00025", "tonnes_per_workday"), ("fuel_stock", "12345.6", "tonnes"),
        ("workers_present", "123.4 / 500", "workers"), ("production_factor", "100.0", "percent"),
        ("water_processed", "12345.6", "m3_per_day"), ("sewage_processed", "12345.6", "m3_per_day"),
        ("electricity_generated", "12345.6", "mwh_per_workday"), ("engineers_present", "123.4 / 150", "workers"),
        ("being_served", "123.4 / 500", "people"), ("waiting", "123.4", "people"), ("staff_present", "123.4 / 500", "workers"),
        ("teachers_present", "12.3 / 50", "workers"), ("doctors_present", "12.3 / 50", "workers"),
        ("crops_in_store", "1234.5 / 5000", "tonnes"), ("crops_in_fields", "1234.5", "tonnes"), ("crop_growth", "100.0", "percent"),
        ("machines_out", "12.3 / 50", "machines"), ("field_workers", "123.4", "workers"), ("vehicles_out", "12.3 / 50", "vehicles"),
        ("out_with_cargo", "100.0", "percent"), ("vehicle_load", "100.0", "percent"), ("full_loads", "100.0", "percent"),
        ("part_loads", "100.0", "percent"), ("parked_with_cargo", "12.3 / 50", "vehicles"), ("destinations_out", "12.3 / 50", "goods"),
        ("destinations_out", "0.00025 / 50", "goods"), ("time_out", "100.0", "percent"),
        ("trash_generated", "0.00025", "tonnes_per_workday"), ("trash_generated", "123.4", "tonnes_per_workday"),
        ("trash_collected", "0.00025", "tonnes_per_workday"), ("trash_collected", "123.4", "tonnes_per_workday"),
        ("trash_stored", "123.4 / 156", "tonnes"), ("stand_full", "100.0", "percent"), ("stand_some_full", "100.0", "percent"),
        ("out_with_load", "100.0", "percent"), ("parked_with_waste", "12.3 / 50", "vehicles"), ("bus_seats", "100.0", "percent"),
        ("mechanisms_out", "12.3 / 50", "mechanisms"), ("trains_out", "12.3 / 50", "trains"), ("train_load", "100.0", "percent"),
        ("parked_with_cargo", "12.3 / 150", "wagons"),
    )
    SUMMARIES = (
        ("runway_shared", "123.45"), ("runway", "123", "1234.5", "12.3"), ("runway_idle", "12345.6", "7"), ("water_summary", "1234.5", "31", "1234.5"),
        ("power_summary", "1234.5", "30", "1234.5"), ("goods_never_gone", "30"), ("service_summary", "123.4", "500", "12.3"),
        ("farm_summary", "1234.5", "5000", "1234.5"), ("distribution_summary_parked", "12.3", "50"),
        ("distribution_summary_gone", "100", "12.3", "50"), ("distribution_summary", "12.3", "50", "100"),
        ("distribution_loads", "33", "33", "34"), ("construction_loads", "33", "33", "34"),
        ("stand_summary_full", "100", "12.3"), ("stand_summary_some_full", "100", "12.3"), ("stand_summary", "12.3", "12.3", "18"),
        ("technical_summary_parked", "12.3", "50"), ("technical_summary", "12.3", "50", "50"), ("lanes_hidden", "12"),
        ("rail_summary_parked", "12.3", "150"), ("rail_summary", "12.3", "50", "100"), ("rail_loads", "33", "33", "34"),
        ("job_routes", "48", "Grain silo", "Electronics", "100", "1234"), ("job_routes_plain", "48", "12345"),
    )
    TITLES = ("heating_history", "water_history", "sewage_history", "power_history", "shop_history", "pub_history",
              "culture_history", "sport_history", "school_history", "kindergarten_history", "hospital_history", "farm_history",
              "distribution_history", "trash_history", "technical_history", "construction_history", "rail_history")

    @classmethod
    def setUpClass(cls):
        header = (ROOT / "stats_font_bounds.h").read_text(encoding="utf-8")
        cls.bounds = {}
        for name, first in (("kLatinAdvance", 0x20), ("kCyrillicAdvance", 0x410)):
            values = re.search(rf"{name}\[\d+\] = \{{(.*?)\}};", header, re.DOTALL)[1]
            cls.bounds.update(enumerate(map(int, re.findall(r"\d+", values)), first))
        others = re.search(r"kOtherAdvance\[\]\[2\] = \{(.*?)\};", header, re.DOTALL)[1]
        cls.bounds.update((int(code, 16), int(width)) for code, width in re.findall(r"\{ (0x\w+), (\d+) \}", others))
        pairs = re.search(r"kPairAdvance\[\]\[3\] = \{(.*?)\};", header, re.DOTALL)[1]
        cls.pairs = {(int(first, 16), int(second, 16)): int(amount)
                     for first, second, amount in re.findall(r"\{ (0x\w+), (0x\w+), (-?\d+) \}", pairs)}
        cls.advances, cls.kerning = (cls.read(SHIPPED_FONT.read_bytes()) if SHIPPED_FONT.is_file()
                                     else (cls.bounds, cls.pairs))
        cls.table = {}
        for line in (ROOT / "stats_strings.ini").read_text(encoding="utf-8").splitlines():
            if line.startswith("["):
                section = cls.table.setdefault(line.strip("[]"), {})
            elif line and not line.startswith(";"):
                key, value = line.split("=", 1)
                section[key.strip()] = value.strip()

    @staticmethod
    def read(data):
        """BMFont, binary, version 3: block 4 has the characters, block 5 the kerning pairs."""
        assert data[:4] == b"BMF\x03"
        advances, kerning, at = {}, {}, 4
        while at < len(data):
            kind, size = struct.unpack_from("<Bi", data, at)
            at += 5
            if kind == 4:
                for record in struct.iter_unpack("<I12xh2x", data[at:at + size]):
                    advances[record[0]] = record[1]
            elif kind == 5:
                for first, second, amount in struct.iter_unpack("<IIh", data[at:at + size]):
                    kerning[first, second] = amount
            at += size
        return advances, kerning

    def width(self, text, size):
        codes = [ord(letter) for letter in text]
        return size / 64 * (sum(self.advances.get(code, 64) for code in codes) +
                            sum(self.kerning.get(pair, 0) for pair in zip(codes, codes[1:])))

    def too_wide(self, table):
        def text(key, *arguments):
            return re.sub(r"\{(\d)\}", lambda match: arguments[int(match[1])], table[key])

        lines = [(22, f"{text(label)}  {value} {text(unit)}  {text(*basis)}")
                 for label, value, unit in self.LANES for basis in self.BASIS]
        lines += [(22, f"{text('load_split', *split)}  {text(*basis)}") for basis in self.BASIS
                  for split in (("0", "67", "33"), ("33", "33", "34"), ("100", "0", "0"))]
        lines += [(22, f"{text(label)} - {text('no_complete_day')}") for label, _, _ in self.LANES]
        goods = [text(key) for key in table if key.startswith("good_")]
        lines += [(22, text("goods_lane", good, "1234.5", share)) for good in goods for share in ("~99", "<0.1", "100")]
        lines += [(22, text("day_averages", text(title), "64")) for title in self.TITLES]
        lines += [(22, text(key)) for key in table if key.endswith("_heading")]
        lines += [(17, text(*summary)) for summary in self.SUMMARIES]
        lines += [(17, text("goods_most_gone", good, "100", "30")) for good in goods]
        lines += [(17, text("construction_summary", "12.3", "50") + text("construction_buses", "100") +
                   text("construction_mechanisms", "12.3", "50"))]
        months = [f"30. {text(f'month_{month}')} 1984" for month in range(1, 13)]
        lines += [(17, text("period_shown", month, month, "64")) for month in months]
        return [(round(self.width(line, size), 1), line) for size, line in lines if self.width(line, size) > self.ROOM]

    def test_every_line_fits_in_both_languages(self):
        for language, table in self.table.items():
            self.assertEqual([], self.too_wide(table), language)

    def test_the_words_that_did_not_fit_are_found(self):
        for language, words in (
                ("en", {"parked_with_waste": "Parked with sewage or waste", "destinations_out": "Out of stock at destinations"}),
                ("ru", {"latest_average": "(последнее среднее за {0} дн.)"}),
                ("ru", {"load_split": "Полные {0}%, неполные {1}%, пустые {2}%"}),
                ("ru", {"stand_full": "Время, когда все контейнеры полны",
                        "no_complete_day": "Данные за полный день пока отсутствуют"})):
            self.assertTrue(self.too_wide({**self.table[language], **words}), words)

    @unittest.skipUnless(SHIPPED_FONT.is_file(), "the game is not installed here")
    def test_the_stand_in_is_never_narrower_than_the_font(self):
        letters = {ord(letter) for table in self.table.values() for key, text in table.items() if "." not in key for letter in text}
        for code, bound in self.bounds.items():
            self.assertGreaterEqual(bound, self.advances[code], chr(code))
        for (first, second), amount in self.kerning.items():
            if first in self.bounds and second in self.bounds:
                self.assertGreaterEqual(self.bounds[first] + self.pairs.get((first, second), 0),
                                        self.advances[first] + amount, chr(first) + chr(second))
        self.assertLessEqual(set(self.pairs), set(self.kerning))
        self.assertLessEqual(max(self.advances[code] for code in letters - set(self.bounds)), 64)

    def test_the_room_is_that_of_the_renderer(self):
        render = (ROOT / RENDER).read_text(encoding="utf-8")
        margin = float(re.search(r"const float room = right - dpi \* ([0-9.]+)f - x;", render)[1])
        self.assertEqual(self.ROOM, 665 / 2 + 305 - 30 - margin)


class Wiring(unittest.TestCase):
    """What the harnesses cannot see: that the plugin itself uses the parts they test."""

    @classmethod
    def setUpClass(cls):
        cls.ini = (ROOT / "stats.ini").read_text(encoding="utf-8")
        cls.stats = (ROOT / "stats.cpp").read_text(encoding="utf-8")
        cls.render = (ROOT / RENDER).read_text(encoding="utf-8")

    def test_each_family_and_the_hook_have_one_switch(self):
        for key, field in (("powerplant", "powerplant"), ("universal_panel_hook", "universalPanelHook"),
                           ("services", "services"), ("farms", "farms"),
                           ("distribution_office", "distributionOffice"), ("trash_stands", "trashStands"),
                           ("technical_services", "technicalServices"), ("trash_tooltips", "trashTooltips"),
                           ("technical_tooltips", "technicalTooltips"),
                           ("construction_office", "constructionOffice"),
                           ("construction_tooltips", "constructionTooltips"),
                           ("rail_distribution_office", "railOffice"), ("rail_distribution_tooltips", "railTooltips"),
                           ("do_job_tickets", "doJobTickets")):
            self.assertEqual(1, len(re.findall(rf"(?m)^{key} = 1$", self.ini)), key)
            self.assertIn(f'ConfigDword("features", "{key}", {int("tooltips" in key)})', self.stats)
            self.assertIn(f"g_statsRuntimeFeatures.{field}", self.stats)

    def test_the_texts_name_the_line_a_full_load_is_drawn_at(self):
        header = (ROOT / "panel_families.h").read_text(encoding="utf-8")
        percent = f'{float(re.search(r"PF_FULL_LOAD_THRESHOLD ([0-9.]+)f", header)[1]) * 100:.0f}%'
        self.assertEqual("85%", percent)
        table = (ROOT / "stats_strings.ini").read_text(encoding="utf-8")
        for key in ("distribution_loads", "construction_loads", "distribution.full", "distribution.part",
                    "construction.full", "construction.part",
                    "rail_loads", "rail.full", "rail.part"):
            lines = re.findall(rf"(?m)^{re.escape(key)} = (.*)$", table)
            self.assertEqual(2, len(lines), key)
            for line in lines:
                self.assertIn(percent, line, key)

    def test_the_lanes_check_themselves_before_anything_is_hooked(self):
        start = self.stats[self.stats.index("int TsmPluginStart(void)"):]
        self.assertLess(start.index("!PanelFamiliesSelfTest(H)"), start.index("InstallTransactionCallProbe()"))
        self.assertLess(start.index("!PanelFamiliesSelfTest(H)"), start.index("InstallInlineHook("))
        self.assertLess(start.index("!DoJobTicketsSelfTest(H)"), start.index("InstallTransactionCallProbe()"))

    def test_the_tickets_hear_of_everything_the_families_do(self):
        # Every call of the walk goes through the function that tells both.
        body = re.sub(r"(?ms)^static void (BeginPanelFamilies|Panels\w+)\(.*?^}$", "", self.stats)
        for call in ("BeginDispatch", "Observe", "RecordUnread", "EndDispatch"):
            self.assertNotIn(f"PanelFamilies{call}(", body)
        for call in ("AbortDispatch", "ReporterPump"):
            self.assertIn(f"PanelFamilies{call}();\n", body)
            self.assertIn(f"DoJobTickets{call}();\n", body)
        self.assertIn("pendingTicketsAssociated = DoJobTicketsAssociateSave(", body)

    def test_the_hook_is_installed_only_when_wanted(self):
        self.assertEqual(1, self.render.count("else if (InstallUniversalPanelHook())"))
        self.assertIn("if (!g_statsRuntimeFeatures.universalPanelHook ||\n"
                      "        !(g_statsRuntimeFeatures.services || g_statsRuntimeFeatures.farms ||\n"
                      "          g_statsRuntimeFeatures.distributionOffice || g_statsRuntimeFeatures.trashStands ||\n"
                      "          g_statsRuntimeFeatures.technicalServices || g_statsRuntimeFeatures.constructionOffice ||\n"
                      "          g_statsRuntimeFeatures.railOffice))",
                      self.render)

    def test_both_build_scripts_know_every_source(self):
        linux = (ROOT / "build-plugin-linux.sh").read_text(encoding="utf-8")
        linux = set(re.search(r'SRC="([^"]+)"', linux)[1].split())
        windows = set(re.findall(r"(\w+)\.cpp", (ROOT / "build.bat").read_text(encoding="utf-8")))
        self.assertEqual(linux, windows)
        self.assertLessEqual({"building_lane", "panel_families", "do_job_tickets", "stats_dashboard"}, linux)

    def test_every_builder_hook_leaves_its_mark(self):
        for source, tag in (("storage_render.cpp", "storage"), ("station_render.cpp", "station"),
                            ("mine_render.cpp", "mine"), (RENDER, "factory")):
            text = (ROOT / source).read_text(encoding="utf-8")
            self.assertEqual(1, text.count(f'StatsRenderNoteWindowSubject("{tag}", window);'), source)

    def test_no_two_lanes_share_an_id_letter_a_folder_or_a_table(self):
        sources = "".join((ROOT / f"{lane}_history.cpp").read_text(encoding="utf-8")
                          for lane in ("storage", "station", "mine", "heat", "water"))
        families = (ROOT / FAMILY).read_text(encoding="utf-8")
        specs = re.findall(r'\{ "(\w+)", "(\w+)", "(\w)", "(\w+)", "(\w+)\\n", "(\w+)\\n", "(\w+)"', families)
        self.assertEqual(8, len(specs))
        jobs = re.findall(r'"(\w+)", "(\w+)", "(\w)", "(\w+)", "(\w+)\\n", "(\w+)\\n", "(\w+)"',
                          (ROOT / JOBS).read_text(encoding="utf-8"))
        self.assertEqual(1, len(jobs))
        specs += jobs
        for field in (1, 3, 4, 5):
            self.assertEqual(len(specs), len({spec[field] for spec in specs}))
        letters = re.findall(r'idPrefix = "(\w)"', sources) + [spec[2] for spec in specs] + ["F"]
        self.assertEqual(len(letters), len(set(letters)), letters)
        tables = re.findall(r'identityMagic = "(\w+)"', sources) + [spec[6] for spec in specs]
        self.assertEqual(len(tables), len(set(tables)), tables)
        self.assertTrue(all(len(table) == 7 for table in tables), tables)
        for spec in specs:
            self.assertNotIn(f'directory = "{spec[1]}"', sources)
            self.assertNotIn(f'"{spec[3]}"', sources)


if __name__ == "__main__":
    unittest.main()
