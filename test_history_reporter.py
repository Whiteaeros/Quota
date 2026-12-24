# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import concurrent.futures
import json
import pathlib
import tempfile
import unittest

import native_toolchain


ROOT = pathlib.Path(__file__).resolve().parent


class HistoryReporter(unittest.TestCase):
    def test_rollover_and_failed_flush(self):
        with tempfile.TemporaryDirectory(prefix="history-reporter-", ignore_cleanup_errors=True) as tmp:
            workspace = pathlib.Path(tmp)
            tool = native_toolchain.find(workspace)
            if not tool:
                self.skipTest("requires MSVC or zig + wine")
            sources = ("history_reporter_harness", "building_lane", "history_binning")
            objects = [workspace / (name + tool.object_suffix) for name in sources]
            with concurrent.futures.ThreadPoolExecutor(3) as pool:
                list(pool.map(lambda name, obj: tool.compile(ROOT / (name + ".cpp"), obj, ROOT),
                              sources, objects))
            exe = workspace / "reporter.exe"
            tool.link(objects, exe)
            try:
                result = tool.run(exe, workspace)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            finally:
                tool.close()
            for name, ids in (("old/test/first", [1, 2]), ("reused/test/first", [3, 5]),
                              ("other/test/first", [6]), ("other/test/second", [7])):
                lines = (workspace / f"stats/{name}.jsonl").read_bytes().splitlines()
                self.assertEqual([json.loads(line)["id"] for line in lines],
                                 [f"T{i:04d}" for i in ids])
            data = (workspace / "stats/save/test/epoch.jsonl").read_bytes()
            self.assertEqual(data.count(b"\r\n"), 600)
            # A failed write leaves every earlier day alone; the following append
            # must be intact too, with no orphaned prefix from the failed day.
            actual = [json.loads(line) for line in data.splitlines()]
            self.assertEqual([(r["d"], r["id"], r["stock"]["stock"]) for r in actual],
                             [(d, f"T{i + 1:04d}", d + i)
                              for d in [*range(1, 200), 201] for i in range(3)])


if __name__ == "__main__":
    unittest.main()
