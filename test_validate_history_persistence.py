# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import pathlib
import re
import unittest


ROOT = pathlib.Path(__file__).resolve().parent


class HistoryPersistenceCharacterization(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.storage = (ROOT / "storage_history.cpp").read_text(encoding="utf-8")
        cls.persistence = (ROOT / "history_persistence.cpp").read_text(encoding="utf-8")
        cls.persistence_header = (ROOT / "history_persistence.h").read_text(encoding="utf-8")
        cls.station = (ROOT / "station_history.cpp").read_text(encoding="utf-8")
        cls.mine = (ROOT / "mine_history.cpp").read_text(encoding="utf-8")
        cls.mine_header = (ROOT / "mine_history.h").read_text(encoding="utf-8")
        cls.heat = (ROOT / "heat_history.cpp").read_text(encoding="utf-8")
        cls.water = (ROOT / "water_history.cpp").read_text(encoding="utf-8")
        cls.heat_header = (ROOT / "heat_history.h").read_text(encoding="utf-8")
        cls.stats = (ROOT / "stats.cpp").read_text(encoding="utf-8")

    def test_storage_schema_one_bytes_and_sidecar_checksum_are_frozen(self):
        self.assertIn(r'\"kind\":\"storage\"', self.storage)
        self.assertIn(r'\"partial\":false}\r\n"', self.storage)
        self.assertIn("formattedLength == strlen(golden)", self.storage)
        self.assertIn("memcmp(formatted, golden, formattedLength) == 0", self.storage)
        self.assertIn("0xB8194A3495D49049ULL", self.storage)

    def test_station_schema_one_bytes_and_sidecar_checksum_are_frozen(self):
        self.assertIn(r'\"kind\":\"station\"', self.station)
        self.assertIn(r'\"partial\":false}\r\n"', self.station)
        self.assertIn("formattedLength == strlen(golden)", self.station)
        self.assertIn("memcmp(formatted, golden, formattedLength) == 0", self.station)
        self.assertIn("0x6CF56980EB956A86ULL", self.station)

    def test_storage_archive_failure_contract_is_preserved(self):
        for contract in (
            "FlushFileBuffers(file) != 0",
            "SetFilePointerEx(file, original, NULL, FILE_BEGIN)",
            "SetEndOfFile(file)",
            "MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH",
            "memcmp(header.magic, lane->identityMagic, 8) == 0",
            "memcmp(content, lane->lineageMagic, prefixLength) != 0",
            "read == expected && memcmp(content, lane->ownerMagic, expected) == 0",
        ):
            self.assertIn(contract, self.persistence)
        self.assertGreaterEqual(self.persistence.count("error == ERROR_PATH_NOT_FOUND"), 3)
        for header, name in (
            ("history_persistence.h", "HISTORY_PERSISTENCE_FILE_CAPACITY"),
            ("storage_history.h", "STORAGE_HISTORY_FILE_CAPACITY"),
            ("m1_collector.h", "M1_HISTORY_FILE_CAPACITY"),
        ):
            source = (ROOT / header).read_text(encoding="utf-8")
            capacity = re.search(rf"#define {name}\s+(\d+)", source)
            self.assertIsNotNone(capacity)
            self.assertGreaterEqual(int(capacity.group(1)), 128)

    def test_every_persisted_lane_seeds_pre_reload_rows_into_its_visible_ring(self):
        storage_archive = self.storage[self.storage.index("static void PumpArchiveSeed") :]
        station_archive = self.station[self.station.index("static void PumpArchiveSeed") :]
        mine_archive = self.mine[self.mine.index("static void AdoptArchiveSeed") :]
        heat_archive = self.heat[self.heat.index("static void AdoptArchiveSeed") :]
        self.assertIn("PublishRenderRow(&row);", storage_archive)
        self.assertIn("PublishRenderRow(&row);", station_archive)
        self.assertIn("PushDay(identity, &day);", mine_archive)
        self.assertIn("PushDay(series, &day);", heat_archive)
        factory = (ROOT / "m1_collector.h").read_text(encoding="utf-8")
        self.assertIn("M1HistoryPublishBatch", factory)
        self.assertIn("InsertDay(g_series[j].days", self.water[self.water.index("void AdoptSeed(") :])

    def test_archive_overflow_keeps_recent_files_instead_of_rejecting_everything(self):
        factory = (ROOT / "m1_collector.h").read_text(encoding="utf-8")
        self.assertNotIn("if (overflow) { reader->fileCount = 0; return false; }", self.persistence)
        self.assertNotIn("++copied > M1_HISTORY_FILE_CAPACITY", factory)
        self.assertNotIn("reader->fileCount = 0; // An incomplete archive selection", factory)
        for source in (self.persistence, factory):
            self.assertIn("ftLastWriteTime.dwHighDateTime", source)
        # What gets evicted is the oldest SESSION, not the oldest file time.
        for source in (self.persistence, factory):
            self.assertIn("HistoryPersistenceReadSourceKey(path, timestamp", source)
            self.assertNotIn("fileTimes", source)
        # The lane that once listed its own files now leaves all of that to the shared reader.
        for call in ("FindFirstFile", "ftLastWriteTime", "CreateFile"):
            self.assertNotIn(call, self.water)
        maintenance = (ROOT / "PERSISTENCE_MAINTENANCE.md").read_text(encoding="utf-8")
        self.assertIn("one JSONL file per process/session epoch", maintenance)
        self.assertIn("Compaction", maintenance)

    def test_shared_archive_rank_and_branch_projection_are_explicit(self):
        self.assertIn("int currentFileRank;", self.persistence_header)
        self.assertIn("reader->currentFileRank = reader->fileIndex;", self.persistence)
        self.assertIn("HistoryPersistenceCompareSources(&reader->keys[i]", self.persistence)
        # The file time is consulted only where it was proven against the file names.
        compare = self.persistence[self.persistence.index("int HistoryPersistenceCompareSources") :]
        order = [compare.index(key) for key in (
            "strcmp(left->stamp, right->stamp)",
            "left->fileTimeProven && right->fileTimeProven && left->fileTime != right->fileTime",
            "left->lastOrdinal != right->lastOrdinal", "left->firstOrdinal != right->firstOrdinal",
            "strcmp(leftPath, rightPath)")]
        self.assertEqual(sorted(order), order)
        self.assertIn("HistoryPersistenceProjectionSelfTest", self.persistence)
        for source in (self.storage, self.station, self.heat, self.mine, self.water):
            self.assertIn("HistoryPersistenceProjectRow", source)
            self.assertIn("archive.currentFileRank", source)
            # Surveyed newest first, then replayed oldest first.
            self.assertIn("HistoryPersistenceBeginReplay(&g_reporter.archive", source)

    def test_epoch_remains_in_durable_and_visible_day_identity(self):
        for source in (self.storage, self.station):
            self.assertIn("strcmp(building->days[i].epoch, row->epoch) == 0", source)
        self.assertIn("strcmp(series->days[i].epoch, day->epoch) == 0", self.heat)
        self.assertIn("strcmp(g_archiveSeed.rows[i].epoch, source->epoch) == 0", self.mine)
        for source in (self.storage, self.station, self.heat, self.mine):
            self.assertIn("CopyFixed", source)

    def test_live_rows_have_newer_rank_than_late_archive_rows(self):
        for source in (self.storage, self.station):
            self.assertIn("HistoryPersistenceProjectRow(&g_reporter.projection, -1", source)
            self.assertIn("if (!g_reporter.projection.liveValid) TruncateRenderAt", source)
            archive = source[source.index("static void PumpArchiveSeed") :]
            self.assertIn("g_reporter.archive.currentFileRank", archive)

    def test_storage_uses_lane_parameterized_persistence_core(self):
        for call in (
            "HistoryPersistenceFormatSchema1Row",
            "HistoryPersistenceParseSchema1Row",
            "HistoryPersistenceSidecarChecksum",
            "HistoryPersistenceLoadSidecar",
            "HistoryPersistenceSaveSidecar",
            "HistoryPersistenceResolveFolder",
            "HistoryPersistenceAssociateSave",
            "HistoryPersistenceAppendRow",
            "HistoryPersistenceBeginArchive",
            "HistoryPersistenceReadArchiveLine",
        ):
            self.assertIn(call, self.storage)
        for descriptor_field in (
            'lane.directory = "storage"',
            'lane.kind = "storage"',
            'lane.idPrefix = "S"',
            'lane.lineagePrefix = "__storage_lineage_"',
            'lane.lineageMagic = "STORLINE1\\n"',
            'lane.ownerMagic = "STOROWNER1\\n"',
            'lane.identityMagic = "STORID1"',
            "lane.validateIdentity = ValidateStorageIdentity",
        ):
            self.assertIn(descriptor_field, self.storage)
        for retired_implementation in (
            "#if 0",
            "ReadStorageLineage",
            "PromoteStorageLineage",
            "struct JsonCursor",
            "ParseValueMap",
        ):
            self.assertNotIn(retired_implementation, self.storage)
        self.assertIn("history_persistence.cpp", (ROOT / "build.bat").read_text(encoding="utf-8"))

    def test_station_uses_lane_parameterized_persistence_core(self):
        for call in (
            "HistoryPersistenceFormatSchema1Row",
            "HistoryPersistenceParseSchema1Row",
            "HistoryPersistenceSidecarChecksum",
            "HistoryPersistenceLoadSidecar",
            "HistoryPersistenceSaveSidecar",
            "HistoryPersistenceResolveFolder",
            "HistoryPersistenceAssociateSave",
            "HistoryPersistenceAppendRow",
            "HistoryPersistenceBeginArchive",
            "HistoryPersistenceReadArchiveLine",
        ):
            self.assertIn(call, self.station)
        for descriptor_field in (
            'lane.directory = "station"',
            'lane.kind = "station"',
            'lane.idPrefix = "T"',
            'lane.lineagePrefix = "__station_lineage_"',
            'lane.lineageMagic = "STATLINE1\\n"',
            'lane.ownerMagic = "STATOWNER1\\n"',
            'lane.identityMagic = "STATID1"',
            "lane.minimumUnitKind = STORAGE_UNIT_MASS",
            "lane.maximumUnitKind = STORAGE_UNIT_COUNT",
            "lane.validateIdentity = ValidateStationIdentity",
        ):
            self.assertIn(descriptor_field, self.station)
        for retired_implementation in (
            "#if 0",
            "ReadStorageLineage",
            "PromoteStorageLineage",
            "struct JsonCursor",
            "ParseValueMap",
            "static int FormatRow",
            "static unsigned long long SidecarChecksum",
        ):
            self.assertNotIn(retired_implementation, self.station)

    def test_current_storage_and_station_envelopes_are_parallel(self):
        for source, kind, prefix in (
            (self.storage + self.persistence, "storage", "S%04d"),
            (self.station + self.persistence, "station", "T%04d"),
        ):
            self.assertIn(rf'\"kind\":\"{kind}\"', source)
            self.assertIn(prefix, source)
            self.assertIn(r'\"stock\":{', source)
            self.assertIn(r'},\"capacity\":{', source)
            self.assertIn(r'},\"unit\":{', source)
            self.assertIn(r'\"complete_scan_weight\":%.17g', source)

    def test_mine_uses_shared_persistence_and_exact_identity_adoption(self):
        for call in (
            "HistoryPersistenceFormatSchema1Row",
            "HistoryPersistenceParseSchema1Row",
            "HistoryPersistenceLoadSidecar",
            "HistoryPersistenceSaveSidecar",
            "HistoryPersistenceResolveFolder",
            "HistoryPersistenceAssociateSave",
            "HistoryPersistenceAppendRow",
            "HistoryPersistenceBeginArchive",
            "HistoryPersistenceReadArchiveLine",
        ):
            self.assertIn(call, self.mine)
        for descriptor_field in (
            'lane.directory = "mine"',
            'lane.kind = "mine"',
            'lane.idPrefix = "M"',
            'lane.lineagePrefix = "__mine_lineage_"',
            'lane.lineageMagic = "MINELINE1\\n"',
            'lane.ownerMagic = "MINEOWN1\\n"',
            'lane.identityMagic = "MINEID1"',
            "lane.minimumUnitKind = STATS_UNIT_UNKNOWN",
            "lane.maximumUnitKind = STATS_UNIT_COUNT",
            "lane.validateIdentity = ValidateMineIdentity",
        ):
            self.assertIn(descriptor_field, self.mine)
        for retired_implementation in (
            "static bool EnsureDirectory",
            "ReadStorageLineage",
            "PromoteStorageLineage",
            "struct JsonCursor",
            "ParseValueMap",
        ):
            self.assertNotIn(retired_implementation, self.mine)
        self.assertNotIn("structuralCount", self.mine)
        self.assertNotIn("Identity* structural", self.mine)
        self.assertIn("ExactAnchor(identity, sample->serializationIndex", self.mine)
        self.assertIn("identity->liveBound && identity->building == sample->building", self.mine)

    def test_mine_rows_and_archive_seed_feed_the_existing_render_ring(self):
        for mapping in (
            "PushPersistenceRow(&row);",
            "row.resources[0].quantity = day.extracted;",
            "row.resources[0].capacity = identity->maxRate;",
            "row.resources[0].unitKind = identity->unitKind;",
            "row.weight = identity->bucketWeight;",
            "row.completeScanWeight = identity->bucketWeight;",
            "PushDay(identity, &day);",
            "HasDay(identity, row.year, row.day, row.epoch)",
            "identity->totalExtracted = summary->totalExtracted;",
            "identity->totalPartial = summary->totalPartial;",
            "HistoryPersistenceProjectRow(&g_reporter.projection, sourceRank",
        ):
            self.assertIn(mapping, self.mine)
        self.assertIn("MINE_PERSISTENCE_RING_CAPACITY", self.mine)
        self.assertIn("MINE_IDENTITY_EVENT_CAPACITY", self.mine)
        self.assertIn("MINE_ARCHIVE_ROW_CAPACITY", self.mine)
        self.assertIn("g_archiveReady", self.mine)
        self.assertIn("ArchivedSummary", self.mine)
        self.assertIn("retained < MINE_HISTORY_RENDER_DAYS", self.mine)
        self.assertIn("row->complete = source->partial ? 0 : source->complete;", self.mine)
        self.assertIn("summary->totalExtracted -", self.mine)
        self.assertIn("g_archiveSeed.rows[duplicate] = candidate;", self.mine)
        self.assertIn("incoming < summary->lastOrdinal", self.mine)
        self.assertIn("candidate.partial - summary->lastPartial", self.mine)

    def test_mine_reporter_and_save_lineage_are_runtime_gated(self):
        self.assertIn("void MineHistoryReporterPump(void);", self.mine_header)
        self.assertIn("bool MineHistoryAssociateSave", self.mine_header)
        self.assertIn("pendingMineAssociated = MineHistoryAssociateSave", self.stats)
        self.assertIn("MineHistoryReporterPump();", self.stats)
        self.assertIn("if (!g_statsRuntimeFeatures.mineHistory)", self.stats)
        self.assertIn("mine=%d", self.stats)

    def test_heat_uses_shared_persistence_with_exact_durable_identity(self):
        for call in (
            "HistoryPersistenceFormatSchema1Row",
            "HistoryPersistenceParseSchema1Row",
            "HistoryPersistenceLoadSidecar",
            "HistoryPersistenceSaveSidecar",
            "HistoryPersistenceResolveFolder",
            "HistoryPersistenceAssociateSave",
            "HistoryPersistenceAppendRow",
            "HistoryPersistenceBeginArchive",
            "HistoryPersistenceReadArchiveLine",
        ):
            self.assertIn(call, self.heat)
        for descriptor_field in (
            'lane.directory = "heat"',
            'lane.kind = "heat"',
            'lane.idPrefix = "H"',
            'lane.lineagePrefix = "__heat_lineage_"',
            'lane.lineageMagic = "HEATLINE1\\n"',
            'lane.ownerMagic = "HEATOWN1\\n"',
            'lane.identityMagic = "HEATID1"',
            "lane.validateIdentity = ValidateHeatIdentity",
        ):
            self.assertIn(descriptor_field, self.heat)
        self.assertIn("ExactAnchor(&g_series[i], serial, qx, qz, signature)", self.heat)
        self.assertNotIn("structuralCount", self.heat)
        self.assertNotIn("Identity* structural", self.heat)

    def test_heat_reporter_archive_and_lineage_are_runtime_gated(self):
        self.assertIn("void HeatHistoryReporterPump(void);", self.heat_header)
        self.assertIn("bool HeatHistoryAssociateSave", self.heat_header)
        self.assertIn("pendingHeatAssociated = HeatHistoryAssociateSave", self.stats)
        self.assertIn("HeatHistoryReporterPump();", self.stats)
        self.assertIn("if (!g_statsRuntimeFeatures.heatHistory)", self.stats)
        self.assertIn("heat=%d", self.stats)
        self.assertIn("g_identityReady", self.heat)
        self.assertIn("g_archiveReady", self.heat)
        self.assertIn("retained < HEAT_HISTORY_RENDER_DAYS", self.heat)
        self.assertIn("source->partial || !source->complete", self.heat)
        self.assertIn("char lineage[HEAT_HISTORY_FOLDER_CAPACITY]", self.heat)
        self.assertIn("HistoryPersistenceResolveFolder(&lane, g_reporter.folder, lineage", self.heat)
        self.assertIn("CopyFixed(lineage, g_reporter.folder", self.heat)

    def test_stands_technical_services_and_construction_offices_keep_their_names_on_disk(self):
        families = (ROOT / "panel_families.cpp").read_text(encoding="utf-8")
        for spec in (
            r'{ "trash", "trash", "G", "__trash_lineage_", "TRSHLINE1\n", "TRSHOWN1\n", "TRSHID2",',
            r'{ "technical", "technical", "K", "__technical_lineage_", "TECHLINE1\n", "TECHOWN1\n", "TECHID2",',
            r'{ "construction", "construction", "C", "__construction_lineage_", "CONSLINE1\n", "CONSOWN1\n", "CONSID2",',
            r'{ "rail_office", "rail_office", "R", "__rail_office_lineage_", "RDO_LINE1\n", "RDO_OWN1\n", "RDO_ID2",',
        ):
            self.assertEqual(1, families.count(spec), spec)
        tickets = (ROOT / "do_job_tickets.cpp").read_text(encoding="utf-8")
        for line in (
            r'"job_tickets", "job_tickets", "J", "__job_tickets_lineage_", "JOBSLINE1\n", "JOBSOWN1\n", "JOBSID1",',
            '{ "from", "to", JOB_GOOD_PREFIX, "trips", "loads", "workdays" };', '#define JOB_GOOD_PREFIX "tons:"',
        ):
            self.assertEqual(1, tickets.count(line), line)
        # Rows are read back by these. The two that are counted from the level are the first two.
        for table, names in (
            ("kStandMetrics", ["generated", "collected", "stored", "all_full", "some_full"]),
            ("kTechnicalMetrics", ["vehicles_out", "out_with_load", "parked_with_waste"]),
            ("kOfficeMetrics", ["vehicles_out", "out_with_cargo", "load", "parked_with_cargo", "goods_gone",
                                "any_gone", "full_loads", "part_loads"]),
            ("kConstructionMetrics", ["vehicles_out", "haulers_with_cargo", "hauler_load", "full_loads",
                                      "part_loads", "bus_riders", "mechanisms_out"]),
        ):
            body = families[families.index(f"const LaneMetric {table}[") :]
            self.assertEqual(names, re.findall(r'\{ "(\w+)",', body[: body.index("};")]))
        self.assertIn("IsStand, StandRow, STAND_GENERATED, STAND_COLLECTED }", families)
        for key in ("trash=%d", "technical=%d", "construction=%d", "rail_office=%d", "job_tickets=%d"):
            self.assertEqual(2, self.stats.count(key))  # the link of a save, and the start

    def test_water_uses_shared_persistence_with_its_own_lineages(self):
        for call in (
            "HistoryPersistenceFormatSchema1Row", "HistoryPersistenceParseSchema1Row",
            "HistoryPersistenceLoadSidecar", "HistoryPersistenceSaveSidecar",
            "HistoryPersistenceIsolateIdentities", "HistoryPersistenceNoteArchivedRow",
            "HistoryPersistenceMergeIdentity", "HistoryPersistenceResolveFolder",
            "HistoryPersistenceAssociateSave", "HistoryPersistenceAppendRow",
            "HistoryPersistenceBeginArchive", "HistoryPersistenceReadArchiveLine",
        ):
            self.assertIn(call, self.water)
        for descriptor_field in (
            'lane.directory = "water"', 'lane.kind = "water"', 'lane.idPrefix = "W"',
            'lane.lineagePrefix = "__water_lineage_"', 'lane.lineageMagic = "WATRLINE1\\n"',
            'lane.ownerMagic = "WATROWN1\\n"', 'lane.identityMagic = "WATRID2"',
            "lane.validateIdentity = ValidateIdentity", "lane.validateRow = ValidateRow",
            "lane.loadState = g_reporter.loadState",
        ):
            self.assertIn(descriptor_field, self.water)
        self.assertIn("pendingWaterAssociated = WaterHistoryAssociateSave", self.stats)
        self.assertIn("pendingHeatAssociated && pendingWaterAssociated && panelsAssociated &&\n"
                      "                          pendingTicketsAssociated;", self.stats)
        # Water used to be linked only when it was on, and this test demanded it. A save made while
        # it was off then left the slot's old link standing. Its switch now stops collection only.
        self.assertNotIn("if (!g_statsRuntimeFeatures.water)", self.stats)
        self.assertIn("waterConfig.enabled = g_statsRuntimeFeatures.water;", self.stats)
        self.assertIn("water=%d", self.stats)
        adopt = self.water[self.water.index("void AdoptContext(void)") :]
        self.assertLess(adopt.index("WriteClosedRows();"), adopt.index("LoadSidecar("))

    def test_reporter_processes_identity_before_rows_and_archive_seed(self):
        storage_pump = self.storage.index("void StorageHistoryReporterPump(void)")
        storage_tail = self.storage[storage_pump:]
        self.assertLess(storage_tail.index("PumpIdentityEvents();"), storage_tail.index("WriteClosedRows("))
        station_pump = self.station.index("void StationHistoryReporterPump(void)")
        station_tail = self.station[station_pump:]
        self.assertLess(station_tail.index("PumpIdentityEvents();"), station_tail.index("WriteClosedRows("))
        for source in (self.storage, self.station, self.mine, self.heat):
            # What the last context closed is on disk before the next one's ids are read.
            adopt = source[source.index("static void ReporterAdoptContext(void)") :]
            self.assertLess(adopt.index("WriteClosedRows("), adopt.index("LoadSidecar("))
        self.assertIn("BeginArchiveSeed()", self.storage)
        self.assertIn("StorageHistoryReporterPump();", self.stats)
        self.assertIn("StationHistoryReporterPump();", self.stats)


class VisibleBranchProjectionBehavior(unittest.TestCase):
    @staticmethod
    def project(groups):
        visible = []
        cutoff = None
        for group in groups:
            admitted = [row for row in group if cutoff is None or row[0] < cutoff]
            visible.extend(admitted)
            if admitted:
                cutoff = min(row[0] for row in admitted)
        return sorted(visible)

    def test_restart_overlap_keeps_older_prefix_and_newer_overlap(self):
        newer = [(3, "new"), (4, "new")]
        older = [(1, "old"), (2, "old"), (3, "old")]
        self.assertEqual(self.project([newer, older]),
                         [(1, "old"), (2, "old"), (3, "new"), (4, "new")])

    def test_rewind_excludes_abandoned_older_future(self):
        newer = [(3, "new"), (4, "new")]
        older = [(day, "old") for day in range(1, 7)]
        self.assertEqual(self.project([newer, older]),
                         [(1, "old"), (2, "old"), (3, "new"), (4, "new")])


if __name__ == "__main__":
    unittest.main()
