# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import json
import tempfile
import unittest
from pathlib import Path

from validate_m1 import load_jsonl, parse_game_records, reconcile


class ValidateM1Tests(unittest.TestCase):
    def test_parses_republic_records_and_reconciles_complete_interval(self):
        stats = """$STAT_RECORD 1
$DATE_DAY 169
$DATE_YEAR 1982
$Resources_Produced
-------------
   clothes 1.0 0.0
$end
$STAT_RECORD 2
$DATE_DAY 171
$DATE_YEAR 1982
$Resources_Produced
-------------
   clothes 4.0 0.0
$end
$DATE_DAY 0
$DATE_YEAR 0
$Resources_Produced
-------------
   clothes 99.0 0.0
$end
$STAT_CITY 0
"""
        rows = [
            {"epoch": "e", "y": 1982, "d": day, "id": entity,
             "out": {"clothes": 1.0}, "partial": False}
            for day in (169, 170, 171) for entity in ("F1", "F2")
        ]
        with tempfile.TemporaryDirectory() as folder:
            stats_path = Path(folder) / "stats.ini"
            jsonl_path = Path(folder) / "e.jsonl"
            stats_path.write_text(stats, encoding="utf-8")
            jsonl_path.write_text("".join(json.dumps(row) + "\n" for row in rows), encoding="utf-8")
            records = parse_game_records(stats_path, "clothes")
            epochs, ignored = load_jsonl([jsonl_path], "clothes")
            results = reconcile(records, epochs, "clothes", 2, 0.01)

        self.assertEqual(ignored, 0)
        self.assertEqual(len(records), 2)
        self.assertEqual(len(results), 1)
        self.assertTrue(results[0][-1])

    def test_rejects_incomplete_entity_coverage(self):
        rows = {"e": {1982 * 365 + 170: [{"out": {"clothes": 2.0}}]}}
        records = [
            type("R", (), {"year": 1982, "day": 169, "ordinal": 1982 * 365 + 169, "quantity": 0.0})(),
            type("R", (), {"year": 1982, "day": 170, "ordinal": 1982 * 365 + 170, "quantity": 2.0})(),
        ]
        self.assertEqual(reconcile(records, rows, "clothes", 2, 0.01), [])

    def test_save_lineage_uses_bounded_write_transaction_queue(self):
        source = Path(__file__).with_name("save_context_trace.h").read_text(encoding="utf-8")
        self.assertIn("SAVE_LINEAGE_EVENT_CAPACITY", source)
        self.assertIn("!(access & GENERIC_WRITE)", source)
        self.assertIn("g_saveWriteCandidateMask == SAVE_SENTINEL_ALL", source)
        self.assertIn("CopyConfirmedSaveFolder", source)
        self.assertIn("QueueSaveLineageEvent", source)
        self.assertNotIn(
            "strcmp(g_saveWriteCandidateSource, g_saveWriteCandidateFolder) != 0", source
        )

    def test_storage_lineage_is_immutable_and_fails_closed(self):
        storage = Path(__file__).with_name("storage_history.cpp").read_text(encoding="utf-8")
        persistence = Path(__file__).with_name("history_persistence.cpp").read_text(encoding="utf-8")
        self.assertIn('lane.ownerMagic = "STOROWNER1\\n"', storage)
        self.assertIn("LINEAGE_INVALID", persistence)
        self.assertIn("if (result != LINEAGE_VALID) return false;", persistence)
        self.assertIn("PromoteLineage", persistence)
        self.assertIn("MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH", persistence)

    def test_factory_lineage_is_immutable_and_fails_closed(self):
        source = Path(__file__).with_name("m1_collector.h").read_text(encoding="utf-8")
        self.assertIn('"FACTOWNER1\\n"', source)
        self.assertIn("M1_LINEAGE_INVALID", source)
        self.assertIn("if (result != M1_LINEAGE_VALID) return false;", source)
        self.assertIn("M1PromoteLineage", source)
        self.assertIn("MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH", source)

    def test_reporter_retries_both_lineages_before_storage_context_adoption(self):
        source = Path(__file__).with_name("stats.cpp").read_text(encoding="utf-8")
        factory_association = source.index("M1AssociateSave(pendingLineage.sourceFolder")
        association = source.index("StorageHistoryAssociateSave(", factory_association)
        storage_pump = source.index("StorageHistoryReporterPump();", association)
        self.assertLess(factory_association, association)
        self.assertLess(association, storage_pump)
        self.assertIn("associated=0 retry=1", source[association:storage_pump])
        self.assertIn("if (!pendingFactoryAssociated)", source[factory_association - 100:association])
        self.assertIn("if (!pendingStorageAssociated)", source[association - 100:storage_pump])
        self.assertIn("if (!g_statsRuntimeFeatures.storageHistory)", source[association - 300:storage_pump])

    def test_each_factory_graph_category_draws_the_shared_time_axis(self):
        source = Path(__file__).with_name("stats_render.cpp").read_text(encoding="utf-8")
        start = source.index("static float DrawActualFactoryHistory(")
        end = source.index("static bool SafeDrawExpandControl", start)
        chart = source[start:end]
        self.assertGreaterEqual(chart.count("DrawTimeAxis(frames, count"), 4)
        self.assertIn("FactoryChartBaseHeight", source[start - 500:end])
        self.assertIn("1200.0f - (newBottom - bottom)", source)
        self.assertIn("series == 1", chart)
        self.assertIn("inputLaneLimit == 0", chart)
        self.assertIn("stockLane + 1 == inputLaneLimit", chart)
        self.assertIn("void* axisFont = AxisFontOr(font);", chart)

    def test_all_zero_graphs_use_the_bottom_baseline_without_offset(self):
        render = Path(__file__).with_name("stats_render.cpp").read_text(encoding="utf-8")
        graph = render[render.index("static bool DrawGraphSegments") :]
        self.assertGreaterEqual(graph.count("allZero ? y + height"), 2)
        self.assertIn("if (!allZero)\n            {\n                command.y0 += verticalOffset;", graph)
        self.assertNotIn("allZero ? y + height * 0.65f", graph)

    def test_factory_archive_is_range_binned_and_atomically_replaced(self):
        collector = Path(__file__).with_name("m1_collector.h").read_text(encoding="utf-8")
        render = Path(__file__).with_name("stats_render.cpp").read_text(encoding="utf-8")
        self.assertIn("M1HistoryBinningSelfTest()", collector)
        self.assertIn("reader.bucketWidth != 1", collector)
        self.assertIn("reader.factories[0].count > STATS_RENDER_FULL_DAYS", collector)
        self.assertIn("outputs[0].quantity != 3.0f", collector)
        self.assertIn("outputs[0].quantity != 6.0f", collector)
        self.assertIn("reader.factories[0].days[1].frame.day != 4", collector)
        self.assertIn("reader.factories[0].count == 7", collector)
        self.assertIn("StatsRenderReplaceHistory", collector)
        self.assertNotIn("StatsRenderSeedFrame", collector)
        self.assertIn("HistoryResponseMatchSelfTest()", render)

    def test_factory_archive_preserves_projection_and_bounded_streaming(self):
        collector = Path(__file__).with_name("m1_collector.h").read_text(encoding="utf-8")
        self.assertIn("HistoryPersistenceInitProjection", collector)
        self.assertIn("HistoryPersistenceProjectRow", collector)
        self.assertIn("HistoryPersistenceCompareSources(&reader->sources[i]", collector)
        self.assertIn("ordinal <= reader->sourceLastOrdinal", collector)
        self.assertIn("M1_HISTORY_LINES_PER_PUMP", collector)
        self.assertNotIn("factory->archiveTruncated", collector)

    def test_factory_requests_are_fifo_and_backpressured_without_cancellation(self):
        collector = Path(__file__).with_name("m1_collector.h").read_text(encoding="utf-8")
        render = Path(__file__).with_name("stats_render.cpp").read_text(encoding="utf-8")
        stats = Path(__file__).with_name("stats.cpp").read_text(encoding="utf-8")
        self.assertIn("RENDER_HISTORY_REQUEST_CAPACITY 16", render)
        self.assertIn("M1_HISTORY_REQUEST_QUEUE_CAPACITY 16", collector)
        self.assertIn("M1_HISTORY_RESPONSE_QUEUE_CAPACITY 4", collector)
        self.assertIn("A, B, A completes in submission order", render)
        self.assertIn("static bool historyRequestPending", stats)
        self.assertIn("if (!reader.active)", collector)
        self.assertNotIn("reader.request.render.requestId != request.render.requestId", collector)

    def test_response_gate_rechecks_and_only_applied_response_advances_consumed_id(self):
        collector = Path(__file__).with_name("m1_collector.h").read_text(encoding="utf-8")
        render = Path(__file__).with_name("stats_render.cpp").read_text(encoding="utf-8")
        replace = render.index("int StatsRenderReplaceHistory")
        acquire = render.index("InterlockedCompareExchange(&g_historyRequestGate, 1, 0)", replace)
        recheck = render.index("HistoryResponseMatches(expected, request", acquire)
        commit = render.index("history->requestId = request->requestId", recheck)
        release = render.index("InterlockedExchange(&g_historyRequestGate, 0)", commit)
        self.assertLess(acquire, recheck)
        self.assertLess(recheck, commit)
        self.assertLess(commit, release)
        self.assertIn("result == STATS_HISTORY_REPLACE_RETRY", collector)
        self.assertIn("result == STATS_HISTORY_REPLACE_APPLIED", collector)

    def test_projection_frontier_uses_other_factories_before_selected_filter(self):
        collector = Path(__file__).with_name("m1_collector.h").read_text(encoding="utf-8")
        parser = collector[collector.index("static bool M1HistoryParseLine") :]
        project = parser.index("HistoryPersistenceProjectRow")
        selected = parser.index("frameFactory->logicalId")
        self.assertLess(project, selected)
        self.assertIn('char newerOther[]', parser)
        self.assertIn('char newerSelected[]', parser)
        self.assertIn('char olderSelected6[]', parser)
        self.assertIn("test.factories[0].count != 2", parser)

    def test_save_switch_drains_stale_work_without_resetting_spsc_indices(self):
        collector = Path(__file__).with_name("m1_collector.h").read_text(encoding="utf-8")
        render = Path(__file__).with_name("stats_render.cpp").read_text(encoding="utf-8")
        reset = render[render.index("void StatsRenderResetHistory") :
                       render.index("static RenderSeries* BeginSeriesWrite")]
        self.assertNotIn("g_historyRequestHead", reset)
        self.assertNotIn("g_historyRequestTail", reset)
        self.assertIn("M1HistoryLoadFenceSelfTest()", collector)
        self.assertIn("M1HistoryLoadMatches", collector)
        self.assertIn("M1HistoryCloseReader(&reader)", collector)
        self.assertIn("request.render.loadState, currentLoad", collector)
        self.assertIn("batch->request.loadState != loadState", collector)

    def test_expected_slots_reclaim_after_apply_and_support_more_than_capacity_sequentially(self):
        render = Path(__file__).with_name("stats_render.cpp").read_text(encoding="utf-8")
        replace = render[render.index("int StatsRenderReplaceHistory") :
                         render.index("static bool Readable")]
        commit = replace.index("InterlockedIncrement(&history->sequence)")
        reclaim = replace.index("ReclaimExpectedHistoryResponse(expected, request)")
        release = replace.index("InterlockedExchange(&g_historyRequestGate, 0)", reclaim)
        self.assertLess(commit, reclaim)
        self.assertLess(reclaim, release)
        self.assertIn("RENDER_FACTORY_CAPACITY + 16", render)
        self.assertIn("if (slot->used) return false", render)
        self.assertIn("ReclaimExpectedForEvictedState", render)


if __name__ == "__main__":
    unittest.main()
