# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""The Wave 2 panels, drawn for real outside the game, and the string table behind them.

wave2_panel_harness.cpp includes the real stats_render.cpp, stands in for the window, the text
queue, the controls and the mouse, and prints one CHECK line per claim.  As in
test_stage1_regressions.py every claim that matters is also shown to fail when the code behind
it is backed out.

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
HARNESS = "wave2_panel_harness.cpp"
# stats_render.cpp is absent on purpose: the harness includes it.
SOURCES = (
    "stats_localization.cpp", "heat_probe.cpp", "heat_history.cpp", "heat_transaction_probe.cpp",
    "history_persistence.cpp", "history_binning.cpp", "storage_span_ring.cpp", "mine_history.cpp", "mine_render.cpp",
    "tsm_util.cpp", "water_history.cpp", "water_probe.cpp", "building_lane.cpp",
    "panel_families.cpp", "do_job_tickets.cpp", "stats_dashboard.cpp",
    "station_history.cpp", "station_render.cpp", "storage_history.cpp", "storage_render.cpp",
)
# The font of the panels, if the game is installed; see LoadFont in panel_harness_game.h.
SHIPPED_FONT = pathlib.Path(os.environ.get("STATS_ARIAL_FNT") or os.path.expanduser(
    "~/.local/share/Steam/steamapps/common/SovietRepublic/media_soviet/fontsbitmap/data/arial.fnt"))
CHECK = re.compile(r"^CHECK (\w+)=(\d)$", re.MULTILINE)
RENDER = "stats_render.cpp"
FAMILY = "panel_families.cpp"

# name -> (source, [(anchor, replacement)], claims that must go red)
MUTATIONS = {
    **{f"{lane}_subject_fault_disables_rendering": (f"{lane}_render.cpp", [
        ("if (!PanelSubject(bytes, building, originalBottom)) return;",
         "if (!ReadPanelSubject(bytes, building, originalBottom)) return;"),
    ], (f"{lane}_subject_and_draw_faults",)) for lane in ("mine", "storage", "station")},
    "lost_subject_disables_factory_builder": (RENDER, [
        ("    __try { return ProbeWindowBuilding(window, low, high, type); }\n"
         "    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }",
         "    return ProbeWindowBuilding(window, low, high, type);"),
    ], ("factory_subject_and_draw_faults", "heat_subject_and_draw_faults", "water_subject_and_draw_faults")),
    "mine_spark_fixed_x": (RENDER, [
        ("anchor = baseX + width - dpi * 90.0f;", "anchor = baseX + dpi * 575.0f;"),
    ], ("mine_spark_right_anchored",)),
    "mine_spark_covers_scrollbar": (RENDER, [
        ("right = anchor < limit ? anchor : limit;", "right = anchor;"),
    ], ("mine_spark_clear_of_scrollbar_and_workers",)),
    "mine_spark_factory_height_hits_workers": (RENDER, [
        ("plotHeight = dpi * 19.0f;", "plotHeight = dpi * 44.0f;"),
    ], ("mine_spark_clear_of_scrollbar_and_workers",)),
    "mine_spark_title_has_rule": (RENDER, [
        ("PanelLabel(font, plotX, titleY, plotWidth, dpi * 18, dpi, PANEL_LABEL_COLOUR,",
         "PanelHeading(font, plotX, titleY, plotWidth, dpi * 18, dpi,"),
    ], ("mine_spark_has_no_rule_or_growth",)),
    "mine_spark_no_hover": (RENDER, [
        ("TooltipHitPoint(g_mineSeriesScratch, count, plotX, plotY, plotWidth, plotHeight,",
         "TooltipHitPoint(g_mineSeriesScratch, 0, plotX, plotY, plotWidth, plotHeight,"),
    ], ("mine_spark_daily_date_and_tonnes",)),
    "mine_spark_accepts_forestry": ("mine_render.cpp", [
        ("g_config.depositMask & MINE_DEPOSIT_MASK_ORE_GRAVEL", "g_config.depositMask"),
    ], ("mine_spark_excludes_forestry_and_wells",)),
    "mine_spark_accepts_wells": ("mine_render.cpp", [
        ("g_config.mineType != 7 || *(int*)(typeDesc + T_BUILDING_TYPE) != 7", "false"),
    ], ("mine_spark_excludes_forestry_and_wells",)),
    "panel_expanders_drift_right": (RENDER, [
        ("return chartX - dpi * 20.0f;", "return chartX;"),
    ], ("heat_history_button_on_left", "water_history_button_on_left", "sewage_history_button_on_left",
        "station_history_buttons_on_left")),
    "the_limit_is_always_the_type_maximum": (FAMILY, [
        ("StatsEffectiveCrew(building, needed)", "needed"),
    ], ("power_counts_open_posts", "services_count_open_posts")),
    "teachers_and_engineers_use_the_workers_limit": (FAMILY, [
        ("StatsEffectiveCrew(building, needSpecialists, true)", "StatsEffectiveCrew(building, needSpecialists)"),
    ], ("power_counts_open_posts", "services_count_open_posts")),
    "no_fleet_means_no_empty_destinations": (FAMILY, [
        ("(office->count || office->emptyCount)", "office->count"),
    ], ("road_empty_pairs_keep_their_names", "rail_stock_is_per_good_and_per_source")),
    "generated_titles_pass_for_custom_names": (FAMILY, [
        ('!wcsncmp(row->custom, L"Building ", 9) || ', ""),
    ], ("road_empty_pairs_keep_their_names",)),
    "any_quantity_at_a_source_counts": (FAMILY, [
        ("if (!unload && stock[good] >= PF_STOCK_NONE)", "if (!unload && stock[good] > 0)"),
    ], ("rail_stock_is_per_good_and_per_source",)),
    "only_one_shelf_is_checked": (FAMILY, [
        ("if (!unload && stock[good] >= PF_STOCK_NONE)", "if (!unload && quantity >= PF_STOCK_NONE)"),
    ], ("rail_stock_is_per_good_and_per_source",)),
    "invalid_sources_have_stock": (FAMILY, [
        ("if (!At<unsigned char>(assignment, PF_A_VALID)) continue;",
         "if (unload && !At<unsigned char>(assignment, PF_A_VALID)) continue;"),
    ], ("invalid_sources_do_not_explain_empty_targets",)),
    "everything_on_the_shelf_is_offered": (FAMILY, [
        ("!IsAssigned(ticks, ticked, typeDesc, recipe, resource, assignmentIndex)",
         "(unload && !IsAssigned(ticks, ticked, typeDesc, recipe, resource, assignmentIndex))"),
    ], ("unticked_meat_is_not_an_offer",)),
    "the_diagnosis_ends_at_the_eighth_pair": (FAMILY, [
        ("anyStock = anyStock || stocked[good];", "if (emptyCount < PANEL_EMPTY_LIMIT) anyStock |= stocked[good];"),
    ], ("a_ninth_pair_can_explain_the_shortage",)),
    "publish_empty_targets_before_the_walk_finishes": (FAMILY, [
        ("NoteEmpty(&detail->empty[emptyCount++], building, typeDesc, offered[good], stocked[good]);",
         "{ NoteEmpty(&detail->empty[emptyCount++], building, typeDesc, offered[good], stocked[good]); "
         "detail->emptyCount = emptyCount; }"),
    ], ("a_partial_destination_list_is_not_published",)),
    "stale_targets_cross_a_load": (FAMILY, [
        ("if (now == g_published->loadState)", "if (true)"),
    ], ("empty_targets_do_not_cross_loads",)),
    "the_last_tooltip_line_is_lost": (RENDER, [
        ("i < n; ++i)\n            PrintTooltipLine", "i + 1 < n; ++i)\n            PrintTooltipLine"),
    ], ("all_panel_tooltips_fit_in_full",)),
    "limits_judged_by_frame_average": (RENDER, [
        ("        if (!frame->observedDays)\n", "        if (true)\n"),
    ], ("factory_multi_day_frames_count_their_days",)),
    "limits_ignore_what_an_input_is_needed_for": (RENDER, [
        ("        float share = day->stockInputs[i].quantity / need;\n",
         "        float share = day->stockInputs[i].quantity;\n"),
    ], ("factory_day_is_judged_once",)),
    "limit_line_takes_no_room": (RENDER, [
        ("    TooltipNote(TT_FACTORY_LIMIT, counts);\n    return dpi * 28.0f;\n",
         "    TooltipNote(TT_FACTORY_LIMIT, counts);\n    return 0.01f;\n"),
    ], ("factory_says_what_held_it_back",)),
    "bucket_averages_stand_for_days": ("storage_span_ring.cpp", [
        ("        if (StorageDayIsEmpty(day->values[resource].quantity)) ++bucket->values[resource].emptyDays;\n",
         ""),
    ], ("storage_summary_counts_days_not_buckets",)),
    "merged_buckets_forget_their_days": ("storage_span_ring.cpp", [
        ("        target->values[resource].fullDays += source->values[resource].fullDays;\n", ""),
    ], ("storage_summary_counts_days_not_buckets", "storage_tooltip_has_date_value_and_days")),
    "months_are_drawn_from_bins": (RENDER, [
        ("        if (!coveredByTail)\n", "        if (true)\n"),
    ], ("storage_last_month_of_200_days", "storage_last_month_of_1600_days",
        "storage_last_month_of_3200_days")),
    "bins_are_found_by_their_first_day": (RENDER, [
        ("        if (FrameLastDay(&frames[firstIndex]) >= start) break;\n",
         "        if (FrameFirstDay(&frames[firstIndex]) >= start) break;\n"),
    ], tuple(f"{lane}_old_month_of_{days}_days_says_what_it_covers"
             for lane in ("storage", "heat", "water", "sewage") for days in (200, 1600, 3200))),
    "days_outside_the_selection_go_unmentioned": (RENDER, [
        ("    if (first >= start && last <= end) return false;\n", "    return false;\n"),
    ], ("storage_old_month_of_1600_days_says_what_it_covers",
        "sewage_old_month_of_1600_days_says_what_it_covers")),
    "one_input_answers_for_all_shortages": (RENDER, [
        ("            summary.inputDays[slot] == summary.limitDays[FACTORY_LIMIT_INPUT_SHORT])\n",
         "            true)\n"),
        ("    if (always != 1) summary.inputSlot = -1;\n", ""),
    ], ("factory_split_shortage_names_no_single_good", "factory_split_shortage_in_multi_day_frames")),
    "coverage_is_that_of_the_frame": (RENDER, [
        ("frames[day].observedDays ? metrics[metric].observedDays : 1;",
         "frames[day].observedDays ? frames[day].observedDays : 1;"),
    ], ("factory_coverage_is_that_of_the_metric",)),
    "pages_without_a_control_to_turn_them": (RENDER, [
        ("    const bool paged = interactionEnabled && orderedCount > maximumVisible &&\n"
         "                       InterlockedCompareExchange(&g_interactionEnabled, 0, 0) > 0;\n",
         "    const bool paged = interactionEnabled && orderedCount > maximumVisible;\n"),
    ], ("storage_does_not_page_without_the_games_control",)),
    "every_page_is_the_first": (RENDER, [
        ("    int page = state->seriesPage, first = page * perPage;\n",
         "    int page = state->seriesPage, first = 0;\n"),
    ], ("storage_pages_reach_every_good_once",)),
    "page_is_never_clamped": (RENDER, [
        ("    if (state->seriesPage > last) state->seriesPage = last;\n", ""),
    ], ("storage_page_follows_the_goods",)),
    "a_shared_pool_has_a_zero_limit": (RENDER, [
        ("presentCount > 0 && StorageHasCapacity(latestCapacity)", "presentCount > 0"),
    ], ("shared_storage_has_no_invented_capacity",)),
    "the_bus_fill_stroke_straddles_the_rules": (RENDER, [
        ("const float inset = isPercent ?", "const float inset = false ?"),
    ], ("bus_fill_stroke_stays_inside_the_rules",)),
    "old_bus_fill_values_exceed_the_axis": (RENDER, [
        ("isPercent ? BusFillPercent(stored) : stored;", "stored;"),
    ], ("bus_fill_label_matches_the_bounded_summary", "bus_fill_stroke_stays_inside_the_rules")),
    "drawn_gaps_pass_for_readings": (RENDER, [
        ("    if (!point->present || !point->observedDays)\n", "    if (!point->present)\n"),
    ], ("station_tooltip_tells_a_drawn_zero_from_a_measured_one",)),
    "points_found_by_index": (RENDER, [
        ("        float at = x + width * (float)(ordinal - first) / (float)span;\n",
         "        float at = x + width * 0.5f * (float)(ordinal - first) / (float)span;\n"),
    ], ("heat_tooltip_says_when_a_day_is_missing", "water_tooltip_says_when_a_day_is_missing")),
    "utility_lanes_are_never_dropped": (RENDER, [
        ("        if (used + (lane + 1 < panel->laneCount ? 22.0f : 0.0f) <= room) fit = lane + 1;\n",
         "        fit = lane + 1;\n"),
    ], ("heat_fits_at_twice_the_scale",)),
    "utility_panels_always_draw_the_ring": (RENDER, [
        ("        span = !(count > 0 && end >= start &&\n", "        span = !(false &&\n"),
    ], ("heat_month_is_daily", "water_month_is_daily", "sewage_month_is_daily")),
    "runway_counts_an_unfinished_day": (RENDER, [
        ("        if (day->fuelStockValid && !runway.known) {", "        if (!runway.known) {"),
    ], ("runway_skips_an_unfinished_day",)),
    "water_panel_for_everybody": (RENDER, [
        ("    return *type >= low && *type <= high ? building : NULL;\n", "    return building;\n"),
    ], ("no_other_window_gets_a_water_panel",)),
}


class Panels(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._directory = tempfile.TemporaryDirectory(prefix="wave2-", ignore_cleanup_errors=True)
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
        if SHIPPED_FONT.is_file():
            shutil.copyfile(SHIPPED_FONT, cls.workspace / "host" / "arial.fnt")
        (cls.workspace / "objects").mkdir()
        with concurrent.futures.ThreadPoolExecutor(cls.workers) as pool:
            list(pool.map(lambda source: cls.toolchain.compile(
                ROOT / source, cls.object(source), ROOT), (HARNESS, *SOURCES)))

    @classmethod
    def object(cls, source):
        return cls.workspace / "objects" / (pathlib.Path(source).stem + cls.toolchain.object_suffix)

    def run_harness(self, name, replacements, *arguments):
        directory = self.workspace / name
        directory.mkdir(exist_ok=True)
        executable = directory / "wave2_panel_harness.exe"
        self.toolchain.link([replacements.get(source, self.object(source))
                             for source in (HARNESS, *SOURCES)], executable)
        completed = self.toolchain.run(executable, self.workspace / "host", *arguments, "", directory)
        self.assertIn(f"FONT {'shipped' if SHIPPED_FONT.is_file() else 'bounds'}", completed.stdout)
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
        if source == RENDER:
            shutil.copyfile(ROOT / HARNESS, directory / HARNESS)
            compiled = HARNESS
        (directory / source).write_text(text, encoding="utf-8", newline="\n")
        output = directory / self.object(compiled).name
        self.toolchain.compile(directory / compiled, output, ROOT)
        return {compiled: output}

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
        self.assertEqual({"translated_panels_do_not_collide": 1, "all_panel_tooltips_fit_in_full": 1}, checks, detail)
        self.assertEqual(0, completed.returncode, detail)

    def test_each_part_backed_out_turns_its_claims_red(self):
        def attempt(name):
            return self.run_harness(name, self.mutate(name), "en")

        with concurrent.futures.ThreadPoolExecutor(max(1, self.workers // 2)) as pool:
            pending = {name: pool.submit(attempt, name) for name in MUTATIONS}
        for name, future in pending.items():
            with self.subTest(mutation=name):
                completed, checks = future.result()
                detail = f"\n{completed.stdout}\n{completed.stderr}"
                self.assertNotEqual(0, completed.returncode, detail)
                for claim in MUTATIONS[name][2]:
                    self.assertEqual(0, checks.get(claim),
                                     f"{claim} still passes with the code backed out{detail}")


class Strings(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.table = {}
        section = None
        for line in (ROOT / "stats_strings.ini").read_text(encoding="utf-8").splitlines():
            if line.startswith("["):
                section = cls.table.setdefault(line.strip("[]"), {})
            elif line and not line.startswith(";"):
                key, value = line.split("=", 1)
                assert key.strip() not in section, f"duplicate {key}"
                section[key.strip()] = value.strip()
        cls.source = (ROOT / "stats_localization.cpp").read_text(encoding="utf-8")

    def compiled(self, name):
        body = self.source[self.source.index(name) :]
        body = body[body.index("{") + 1 : body.index("\n};")]
        literals = re.findall(r'L?"((?:[^"\\]|\\.)*)"', body)
        literals = [re.sub(r"\\x([0-9A-F]{4})", lambda code: chr(int(code[1], 16)), literal) for literal in literals]
        return [literal.replace('\\"', '"').replace("\\\\", "\\") for literal in literals]

    def test_both_languages_hold_exactly_the_compiled_keys(self):
        keys = self.compiled("kKeys[STATS_TEXT_COUNT]")
        self.assertEqual({"en", "ru"}, set(self.table))
        for language in ("en", "ru"):
            self.assertEqual(sorted(keys), sorted(self.table[language]))
        header = (ROOT / "stats_localization.h").read_text(encoding="utf-8")
        body = header[header.index("enum StatsTextId") : header.index("STATS_TEXT_COUNT")]
        self.assertEqual(len(keys), len(re.findall(r"^    STATS_TEXT_\w+,", body, re.MULTILINE)))

    def test_the_english_table_is_the_compiled_fallback(self):
        keys = self.compiled("kKeys[STATS_TEXT_COUNT]")
        self.assertEqual({key: self.table["en"][key] for key in keys},
                         dict(zip(keys, self.compiled("kEnglish[STATS_TEXT_COUNT]"), strict=True)))

    def test_translations_take_the_same_arguments_and_fit(self):
        for key, english in self.table["en"].items():
            russian = self.table["ru"][key]
            self.assertEqual(sorted(re.findall(r"\{\d\}", english)),
                             sorted(re.findall(r"\{\d\}", russian)), key)
            for text in (english, russian):
                self.assertTrue(text)
                self.assertLess(len(text), 512, key)
        # A larger table is refused whole, and every language falls back to English.
        capacity = int(re.search(r"#define STATS_TABLE_CAPACITY (\d+)", self.source)[1])
        self.assertLess((ROOT / "stats_strings.ini").stat().st_size, capacity)

    def test_both_ini_files_are_crlf_without_a_bom(self):
        for name in ("stats.ini", "stats_strings.ini"):
            data = (ROOT / name).read_bytes()
            self.assertFalse(data.startswith(b"\xef\xbb\xbf"), name)
            self.assertEqual(data.count(b"\n"), data.count(b"\r\n"), name)
            self.assertEqual(data.count(b"\r"), data.count(b"\r\n"), name)
            self.assertTrue(data.endswith(b"\r\n"), name)

    def test_the_water_lane_is_on_and_checks_itself_first(self):
        ini = (ROOT / "stats.ini").read_text(encoding="utf-8")
        self.assertRegex(ini, r"(?m)^water = 1$")
        self.assertRegex(ini, r"(?m)^water_tooltips = 1$")
        stats = (ROOT / "stats.cpp").read_text(encoding="utf-8")
        self.assertIn("(!WaterHistorySelfTest() || !HeatSpanRingSelfTest())", stats)


if __name__ == "__main__":
    unittest.main()
