# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import pathlib
import re
import unittest


ROOT = pathlib.Path(__file__).resolve().parent


class HeatHistorySourceContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.stats = (ROOT / "stats.cpp").read_text(encoding="utf-8")
        cls.history = (ROOT / "heat_history.cpp").read_text(encoding="utf-8")
        cls.history_header = (ROOT / "heat_history.h").read_text(encoding="utf-8")
        cls.persistence = (ROOT / "history_persistence.cpp").read_text(encoding="utf-8")
        cls.render = (ROOT / "stats_render.cpp").read_text(encoding="utf-8")
        cls.features = (ROOT / "stats_features.h").read_text(encoding="utf-8")
        cls.strings = (ROOT / "stats_strings.ini").read_text(encoding="utf-8")

    def test_transaction_capture_preserves_factory_aggregate_and_callsite_one(self):
        self.assertIn("double produced;", self.stats)
        self.assertIn("double callsite1Produced;", self.stats)
        self.assertIn("metric->produced +=", self.stats)
        self.assertIn("metric->callsite1Produced +=", self.stats)
        self.assertIn("metric->callsite1Observed = 1", self.stats)
        self.assertIn("if (!captured->resources[resource].callsite1Observed) continue", self.stats)
        self.assertIn("captured->resources[resource].callsite1Produced", self.stats)

    def test_heat_history_requests_shared_transaction_hook(self):
        request = re.search(
            r"bool transactionRequested =(?P<body>.*?);",
            self.stats,
            re.DOTALL,
        )
        self.assertIsNotNone(request)
        self.assertIn("g_statsRuntimeFeatures.heatHistory", request.group("body"))
        self.assertIn("HeatHistorySetTransactionHookInstalled", self.stats)

    def test_heat_flow_is_direct_sum_then_normalized_at_publication(self):
        self.assertIn("day->generatedRaw += accepted->resources[i].produced", self.history)
        self.assertIn("day->fuelConsumed += accepted->resources[i].consumed", self.history)
        self.assertIn("source->generatedRaw * g_config.heatGJDisplayFactor / exposure", self.history)
        self.assertIn("source->fuelConsumed / exposure", self.history)
        self.assertNotIn("generatedRaw += accepted->resources[i].produced *", self.history)

    def test_flow_normalization_fails_closed_on_small_exposure(self):
        self.assertIn("HEAT_HISTORY_MIN_WORKDAY_EXPOSURE = 0.25", self.history)
        self.assertRegex(
            self.history,
            r"exposure\s*>=\s*HEAT_HISTORY_MIN_WORKDAY_EXPOSURE",
        )
        self.assertIn("target->generatedValid = flowExposureValid", self.history)
        self.assertIn("target->fuelConsumedValid = flowExposureValid", self.history)

    def test_non_flow_lanes_remain_ordinary_weighted_means(self):
        for expression in (
            "source->workersWeighted / source->stateWeight",
            "source->workersMaxWeighted / source->stateWeight",
            "source->factorWeighted / source->stateWeight",
            "source->stockWeighted / source->stockWeight",
            "source->capacityWeighted / source->stockWeight",
        ):
            self.assertIn(expression, self.history)

    def test_persistence_uses_published_values_without_double_normalization(self):
        self.assertIn("BuildRenderDay(source, &day)", self.history)
        self.assertIn("day.generatedGJ, 0.0, row.weight", self.history)
        self.assertIn("day.fuelConsumed, 0.0, row.weight", self.history)
        self.assertNotIn("row.resources[0].quantity = source->generatedRaw", self.history)
        self.assertIn("Bucket bucket;", self.history)
        self.assertIn("StoredDay days[HEAT_HISTORY_RENDER_DAYS]", self.history)
        self.assertNotIn("int archived;", self.history)

    def test_live_bucket_is_separate_and_all_series_close_on_rollover(self):
        self.assertIn("static Bucket* OpenBucket(Series* series)", self.history)
        self.assertNotIn("static Day* OpenDay", self.history)
        prepare = self.history[self.history.index("static bool PrepareDate") :]
        self.assertIn("if (g_series[i].used) CloseBucket(&g_series[i], forcePartial);", prepare)
        retire = self.history.split("static void RetireSeries(int slot)", 1)[1].split("\n}", 1)[0]
        self.assertLess(retire.index("CloseBucket(series, 1);"), retire.index("series->building = NULL;"))
        self.assertIn("g_byAddress.erase(series->building, slot);", retire)
        self.assertIn("series->gone = 1;", retire)
        for handler in ("HeatHistoryObserveBuildingTypeChange", "HeatHistoryEndDispatch"):
            body = self.history.split("void " + handler + "(", 1)[1].split("\n}", 1)[0]
            self.assertIn("RetireSeries(i);", body)

    def test_epoch_is_part_of_dedup_with_calendar_first_order(self):
        self.assertIn("strcmp(series->days[i].epoch, day->epoch) == 0", self.history)
        year = self.history.index("if (year != existing->render.year)")
        day = self.history.index("if (day != existing->render.day)")
        epoch = self.history.index("return strcmp(epoch, existing->epoch);")
        self.assertLess(year, day)
        self.assertLess(day, epoch)
        self.assertIn("ring.days[0].render.day == 9", self.history)
        self.assertIn("ring.days[HEAT_HISTORY_RENDER_DAYS - 1].render.day == HEAT_HISTORY_RENDER_DAYS + 8",
                      self.history)
        self.assertIn("ring.dayCount != 2", self.history)
        self.assertIn('strcmp(ring.days[0].epoch, "E01")', self.history)
        archived = self.history[self.history.index("static int CompareArchivedRows") :]
        self.assertLess(archived.index("if (left->year != right->year)"),
                        archived.index("return strcmp(left->epoch, right->epoch);"))

        def visible_branch(newer, older):
            visible = {day: ("new", value) for day, value in newer}
            cutoff = min(visible)
            for day, value in older:
                if day < cutoff:
                    visible[day] = ("old", value)
            return [(day, *visible[day]) for day in sorted(visible)]

        restart = visible_branch([(3, "new-3"), (4, "new-4")],
                                 [(1, "old-1"), (2, "old-2"), (3, "old-3")])
        self.assertEqual([(1, "old", "old-1"), (2, "old", "old-2"),
                          (3, "new", "new-3"), (4, "new", "new-4")], restart)

        abandoned_disk_rows = [(1, "old-1"), (2, "old-2"), (3, "old-3"),
                               (4, "old-4"), (5, "old-5"), (6, "old-6")]
        rewind = visible_branch([(3, "new-3"), (4, "new-4")], abandoned_disk_rows)
        self.assertEqual([(1, "old", "old-1"), (2, "old", "old-2"),
                          (3, "new", "new-3"), (4, "new", "new-4")], rewind)
        self.assertEqual([5, 6], [day for day, _ in abandoned_disk_rows if day > 4])
        self.assertIn("HistoryPersistenceProjectionSelfTest", self.persistence)

    def test_archive_seed_uses_explicit_newest_first_branch_projection(self):
        self.assertIn("HistoryPersistenceProjectRow(&g_reporter.projection, sourceRank",
                      self.history)
        self.assertIn("g_reporter.archive.currentFileRank", self.history)
        self.assertIn("HistoryPersistenceInitProjection(&g_reporter.projection",
                      self.history)

    def test_abort_republishes_partial_state_and_calendar_gaps_propagate(self):
        abort = self.history[self.history.index("void HeatHistoryAbortDispatch") :]
        self.assertLess(abort.index("bucket.partial = 1;"), abort.index("Publish();"))
        prepare = self.history[self.history.index("static bool PrepareDate") :]
        self.assertIn("g_pendingGap = 1;", prepare)
        self.assertIn("g_incompleteOrdinal = year * 365 + day;", prepare)
        self.assertIn("IsPreviousCalendarDay(previous, ordinal)", self.history)
        self.assertIn("firstDay.render.partial = 1;", self.history)
        self.assertIn("IsPreviousCalendarDay(&firstDay, 367)", self.history)
        begin = self.history[self.history.index("void HeatHistoryBeginDispatch") :]
        invalid = begin[begin.index("if (!PrepareDate") :]
        self.assertLess(invalid.index("Publish();"), invalid.index("InterlockedIncrement(&g_sequence);"))

    def test_archive_requires_complete_exact_metric_set(self):
        for metric in (
            '"generated_gj_per_workday"',
            '"fuel_per_workday"',
            '"fuel_stock"',
            '"staffing"',
            '"factor"',
        ):
            self.assertIn(metric, self.history)
        self.assertIn("source->resourceCount != HEAT_METRIC_COUNT", self.history)
        self.assertIn("source->partial || !source->complete", self.history)
        self.assertIn("strcmp(source->resources[i].name, names[i])", self.history)
        self.assertIn("source->resources[2].quantity > source->resources[2].capacity", self.history)
        # Staffing capacity is now the chosen target, not an upper bound on today's presence.
        self.assertNotIn("source->resources[3].quantity > source->resources[3].capacity", self.history)
        self.assertNotIn("day.workers <= day.workersMax", self.history)

    def test_collection_waits_for_both_persistence_seeds(self):
        self.assertIn("char folder[HEAT_HISTORY_FOLDER_CAPACITY]", self.history_header)
        self.assertIn("char epoch[HEAT_HISTORY_EPOCH_CAPACITY]", self.history_header)
        self.assertIn("PersistenceReady(g_identityReady, g_archiveReady)", self.history)
        self.assertIn("!PersistenceReady(1, 1)", self.history)
        self.assertIn("archiveHealthy", self.history_header)
        self.assertIn("droppedRows", self.history_header)
        self.assertIn("ioErrors", self.history_header)

    def test_fresh_context_bootstrap_retries_without_disabling_collection(self):
        reporter = self.history[self.history.index("static void ReporterAdoptContext") :]
        self.assertIn("request.request == g_reporter.request && g_reporter.contextResolved", reporter)
        resolve = reporter.index("if (!HistoryPersistenceResolveFolder")
        # Both seeds are published by the archive pump, which nothing starts before this.
        self.assertLess(resolve, reporter.index("BeginArchiveSeed()"))
        pump = self.history[self.history.index("static void PumpArchiveSeed(void)") :]
        self.assertIn("PublishIdentitySeed(); FinishArchiveSeed(); return;", pump)
        unresolved = reporter[resolve:reporter.index("return;", resolve)]
        self.assertNotIn("g_archiveHealthy", unresolved)
        self.assertNotIn("g_ioErrors", unresolved)
        begin = self.history[self.history.index("void HeatHistoryBeginDispatch") :]
        gate = begin[:begin.index("if (!PrepareDate")]
        self.assertNotIn("g_archiveHealthy", gate)

    def test_exact_identity_self_test_rejects_coordinate_and_signature_changes(self):
        self.assertIn("ExactAnchor(&exact, 58, 401, -20, signature)", self.history)
        self.assertIn("ExactAnchor(&exact, 58, 400, -21, signature)", self.history)
        self.assertIn('HeatSignature("heating_plant", "heat", "oil"', self.history)

    def test_heat_rates_keep_workday_basis_with_short_day_labels(self):
        self.assertIn("STATS_TEXT_GJ_PER_WORKDAY", self.render)
        self.assertIn("STATS_TEXT_TONNES_PER_WORKDAY", self.render)
        self.assertIn("gj_per_workday = GJ/day", self.strings)
        self.assertIn("tonnes_per_workday = t/day", self.strings)
        self.assertNotIn("STATS_TEXT_GJ_PER_DAY", self.render)
        self.assertNotIn("STATS_TEXT_TONNES_PER_DAY", self.render)

    def test_missing_transaction_invalidates_flow_instead_of_publishing_zero(self):
        self.assertIn("day->flowInvalid = 1", self.history)
        self.assertIn("source->generatedValid && source->fuelConsumedValid", self.history)
        self.assertIn("!source->flowInvalid", self.history)

    def test_renderer_keeps_heat_in_independent_fault_domain(self):
        self.assertIn('faultFilter("stats heating panel"', self.render)
        self.assertIn("g_heatRenderEnabled", self.render)
        heat_handler = re.search(
            r'faultFilter\("stats heating panel".*?\n\s*\}', self.render, re.DOTALL
        )
        self.assertIsNotNone(heat_handler)
        self.assertNotIn("g_renderEnabled", heat_handler.group(0))

    def test_semantic_labels_do_not_claim_delivery_or_utilization(self):
        self.assertIn("heat_generated = Heat generated", self.strings)
        self.assertIn("workers_present = Workers present", self.strings)
        self.assertIn("STATS_TEXT_HEAT_GENERATED", self.render)
        self.assertIn("STATS_TEXT_WORKERS_PRESENT", self.render)
        self.assertNotIn('L"Workers / maximum"', self.render)
        self.assertNotIn('L"Heat delivered"', self.render)
        self.assertIn("delivered=unavailable", self.stats)
        self.assertIn("capacity_model=demand", self.stats)

    def test_feature_is_compile_in_runtime_on_after_live_validation(self):
        self.assertIn("#define STATS_FEAT_HEAT_HISTORY 1", self.features)
        ini = (ROOT / "stats.ini").read_text(encoding="utf-8")
        self.assertRegex(ini, r"(?m)^heat_history = 1$")
        self.assertRegex(ini, r"(?m)^heat_render = 1$")


if __name__ == "__main__":
    unittest.main()
