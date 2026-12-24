# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Nov 24 building -> town lookup, using synthetic game objects and real Windows SEH."""

from pathlib import Path
import shutil
import tempfile
import unittest

import native_toolchain


ROOT = Path(__file__).resolve().parent


class Town(unittest.TestCase):
    def test_lookup_and_backouts(self):
        temp = tempfile.TemporaryDirectory(prefix="town-", ignore_cleanup_errors=True)
        self.addCleanup(temp.cleanup)
        workspace = Path(temp.name)
        toolchain = native_toolchain.find(workspace)
        if not toolchain:
            self.skipTest("needs MSVC on Windows or zig + wine on Linux")
        self.addCleanup(toolchain.close)
        header = (ROOT / "stats_town.h").read_text(encoding="utf-8")
        for claim, old, new in (
            (None, None, None),
            ("assigned", "building + 0x108", "building + 0x100"),
            ("outside", "out[0] = 0;", ""),
            ("unreadable_name", "__except (EXCEPTION_EXECUTE_HANDLER) { return false; }",
             "__except (EXCEPTION_EXECUTE_HANDLER) { return true; }"),
            ("short_buffer", " && i < cap", ""),
        ):
            with self.subTest(backed_out=claim):
                directory = workspace / (claim or "fixed")
                directory.mkdir()
                harness = directory / "town_harness.cpp"
                shutil.copyfile(ROOT / harness.name, harness)
                if claim:
                    self.assertEqual(header.count(old), 1)
                    (directory / "stats_town.h").write_text(header.replace(old, new), encoding="utf-8")
                obj = harness.with_suffix(toolchain.object_suffix)
                exe = harness.with_suffix(".exe")
                toolchain.compile(harness, obj, ROOT)
                toolchain.link([obj], exe)
                run = toolchain.run(exe)
                self.assertEqual(run.returncode, 1 if claim else 0, run.stdout + run.stderr)
                self.assertIn(f"CHECK {claim}=0" if claim else "CHECK fault=1", run.stdout)
