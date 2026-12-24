# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Save-switch (load-state) seam regression.

Load save A, return to the main menu, load save B in the same running game, and
every panel used to render as literally the vanilla game: the render-thread
ownership latch in stats_render.cpp still held the retired UI thread's id, so
every panel draw was rejected (`hook_calls=1727 panels=0`).  Fixed in f6f3f9c.

The release blocker shipped because no test loaded a second save and the suites
asserted rows reached disk rather than history reaching the panel.  These two
tests close that gap:

  * the first drives save_switch_seam_harness.exe, which links the REAL renderer
    and the REAL five collectors, and asserts that after the seam every lane
    claims the render thread on a NEW thread id and has panel-visible history
    for the new save;

  * the second rebuilds the SAME harness against a mechanically reverted copy of
    stats_render.cpp - the one `InterlockedExchange(&g_renderThreadId, 0)` line
    f6f3f9c added - and asserts that it FAILS, with the lanes reporting claim=0.
    Without this, a green first test would prove nothing about the seam.  The
    patch step also asserts the fixed line is present, so deleting the fix breaks
    this test loudly instead of silently making both builds identical.

KNOWN BLIND SPOT - found by WRSR-Terra-1 (branch seam-tests, c0c4908)
---------------------------------------------------------------------
These tests do NOT verify the storage and station reporter clears.  Remove the
`ClearRender()` call from ReporterAdoptContext in
storage_history.cpp or station_history.cpp and everything here still passes:
the assertions are "save B became VISIBLE", which stale save-A state satisfies
just as well as a correct clear does, and the harness's VisibleDays accessors
return empty regardless so they never touch the stale object.

So a green run of this file is not evidence about that step of the seam.  That
step is covered by test_reporter_clear_seam.py, which drives Terra-1's per-lane
harnesses two-directionally and asserts the postcondition DIRECTLY
(g_render.buildingCount == 0).  Terra-1's original tests for this lived here and
failed by design, because what they asserted - that THIS harness catches the
mutation - is not true; they were moved rather than dropped.

The one piece kept here from that work is build()'s preference for a patched
copy in `source_directory` over the checked-out source: without it, a future
mutation test in this file that patches anything in HARNESS_SOURCES would
silently compile the UNpatched original and pass for the wrong reason.
"""

import os
import pathlib
import re
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parent

# The exact line f6f3f9c added inside StatsRenderResetHistory, with the statement
# that follows it, so the anchor cannot match anywhere else in the file.
SEAM_RESET = (
    "    InterlockedExchange(&g_renderThreadId, 0);\n"
    "    for (int i = 0; i < RENDER_SERIES_CAPACITY; i++)"
)
SEAM_RESET_REVERTED = "    for (int i = 0; i < RENDER_SERIES_CAPACITY; i++)"

LANES = ("factory", "heat", "mine", "station", "storage")

PASS_LINE = re.compile(
    r"^PASS (?P<pass>\w+) thread=(?P<thread>\d+) lane=(?P<lane>\w+) "
    r"claim=(?P<claim>\d+) days=(?P<days>-?\d+) loadstate=(?P<loadstate>-?\d+)$"
)

# Mirrors the two constants in the harness.
LOAD_A = 0x5A5A0001
LOAD_B = 0x5B5B0002

HARNESS_SOURCES = (
    "stats_localization.cpp",
    "heat_history.cpp",
    "storage_history.cpp",
    "storage_span_ring.cpp",
    "station_history.cpp",
    "mine_history.cpp",
    "history_persistence.cpp",
    "history_binning.cpp",
    "heat_probe.cpp",
    "water_probe.cpp",
    "water_history.cpp",
    "building_lane.cpp",
    "panel_families.cpp", "do_job_tickets.cpp", "stats_dashboard.cpp",
)


def find_vcvars():
    candidates = []
    if os.environ.get("VCVARS"):
        candidates.append(pathlib.Path(os.environ["VCVARS"]))
    visual_studio = pathlib.Path(r"C:\Program Files\Microsoft Visual Studio\2022")
    candidates.extend(
        visual_studio / edition / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
        for edition in ("Community", "BuildTools", "Professional", "Enterprise")
    )
    return next((candidate for candidate in candidates if candidate.is_file()), None)


def parse_passes(output):
    passes = {}
    for line in output.splitlines():
        match = PASS_LINE.match(line.strip())
        if match:
            lanes = passes.setdefault(match.group("pass"), {})
            lanes[match.group("lane")] = {
                "thread": int(match.group("thread")),
                "claim": int(match.group("claim")),
                "days": int(match.group("days")),
                "loadstate": int(match.group("loadstate")),
            }
    return passes


class SaveSwitchSeamTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.name != "nt":
            raise unittest.SkipTest("the renderer and its collectors are Windows-only")
        cls.vcvars = find_vcvars()
        if cls.vcvars is None:
            raise RuntimeError("MSVC vcvars64.bat was not found; set VCVARS to its path")
        cls._directory = tempfile.TemporaryDirectory(prefix="save-switch-seam-")
        cls.workspace = pathlib.Path(cls._directory.name)

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_directory"):
            cls._directory.cleanup()

    def build(self, name, source_directory):
        """Compile the harness. `source_directory` supplies stats_render.cpp.

        The harness does `#include "stats_render.cpp"`, which C++ resolves
        relative to the INCLUDING file first, so dropping a patched copy beside a
        copy of the harness is enough to swap the renderer without touching the
        repository.  Everything else still comes from ROOT via /I.
        """
        build_directory = self.workspace / name
        build_directory.mkdir(parents=True, exist_ok=True)
        executable = build_directory / "save_switch_seam_harness.exe"
        arguments = [
            "cl", "/nologo", "/std:c++17", "/EHsc", "/MT", "/W3",
            f"/I{ROOT}",
            f"/Fo{build_directory}\\", f"/Fd{build_directory}\\", f"/Fe{executable}",
            str(source_directory / "save_switch_seam_harness.cpp"),
            *(str(source_directory / source if (source_directory / source).is_file()
                  else ROOT / source) for source in HARNESS_SOURCES),
            "/link", "kernel32.lib", "user32.lib",
        ]
        script = build_directory / "build.cmd"
        script.write_text(
            "@echo off\n"
            f'call "{self.vcvars}" >nul\n'
            "if errorlevel 1 exit /b 1\n"
            f"{subprocess.list2cmdline(arguments)}\n",
            encoding="ascii",
        )
        completed = subprocess.run(
            ["cmd.exe", "/d", "/c", str(script)],
            cwd=build_directory, capture_output=True, text=True, timeout=600,
        )
        self.assertEqual(
            0, completed.returncode,
            f"{name} harness compilation failed\n"
            f"stdout:\n{completed.stdout}\nstderr:\n{completed.stderr}",
        )
        return executable

    def run_harness(self, executable, name):
        data_directory = self.workspace / f"{name}-data"
        data_directory.mkdir(parents=True, exist_ok=True)
        completed = subprocess.run(
            [str(executable), str(data_directory)],
            capture_output=True, text=True, timeout=300,
        )
        return completed

    def revert_the_fix(self):
        """Copy the harness plus a stats_render.cpp with f6f3f9c backed out."""
        directory = self.workspace / "reverted-src"
        directory.mkdir(parents=True, exist_ok=True)
        # Read through universal newlines and write back with "\n": the checkout may
        # be CRLF or LF depending on core.autocrlf, and the anchor below must match
        # either. The compiler does not care which the copy uses.
        renderer = (ROOT / "stats_render.cpp").read_text(encoding="utf-8")
        self.assertEqual(
            1, renderer.count(SEAM_RESET),
            "StatsRenderResetHistory no longer clears g_renderThreadId at the "
            "load-state seam. That is the f6f3f9c fix; if it was deliberately "
            "moved, move this anchor with it - do not delete this test.",
        )
        (directory / "stats_render.cpp").write_text(
            renderer.replace(SEAM_RESET, SEAM_RESET_REVERTED),
            encoding="utf-8", newline="\n",
        )
        (directory / "save_switch_seam_harness.cpp").write_text(
            (ROOT / "save_switch_seam_harness.cpp").read_text(encoding="utf-8"),
            encoding="utf-8", newline="\n",
        )
        return directory

    def test_every_panel_lane_repopulates_across_a_save_switch(self):
        completed = self.run_harness(self.build("fixed", ROOT), "fixed")
        self.assertEqual(
            0, completed.returncode,
            f"harness reported failures\nstdout:\n{completed.stdout}\n"
            f"stderr:\n{completed.stderr}",
        )
        passes = parse_passes(completed.stdout)
        self.assertEqual({"sessionA", "foreign", "sessionB"}, set(passes))

        session_a, foreign, session_b = (
            passes["sessionA"], passes["foreign"], passes["sessionB"]
        )
        thread_a = session_a["factory"]["thread"]
        thread_b = session_b["factory"]["thread"]
        # Without a thread-id change the seam is not crossed and the whole test
        # would have passed before f6f3f9c too.
        self.assertNotEqual(thread_a, thread_b)
        self.assertNotEqual(thread_a, foreign["factory"]["thread"])

        for lane in LANES:
            with self.subTest(lane=lane):
                self.assertEqual(1, session_a[lane]["claim"])
                self.assertGreater(session_a[lane]["days"], 0)
                self.assertEqual(LOAD_A, session_a[lane]["loadstate"])
                # The latch must still reject a foreign thread inside a save.
                self.assertEqual(0, foreign[lane]["claim"])
                # ...and must be reclaimable by the new thread after the seam,
                # with history for the new save behind it.
                self.assertEqual(1, session_b[lane]["claim"])
                self.assertGreater(session_b[lane]["days"], 0)
                self.assertEqual(LOAD_B, session_b[lane]["loadstate"])

    def test_the_same_harness_fails_when_the_seam_reset_is_reverted(self):
        completed = self.run_harness(
            self.build("reverted", self.revert_the_fix()), "reverted"
        )
        self.assertNotEqual(
            0, completed.returncode,
            "the harness PASSED against a renderer with f6f3f9c backed out, so it "
            "does not actually test the save-switch seam\n"
            f"stdout:\n{completed.stdout}",
        )
        passes = parse_passes(completed.stdout)
        for lane in LANES:
            with self.subTest(lane=lane):
                # Save A must still work - the revert only breaks the seam.
                self.assertEqual(1, passes["sessionA"][lane]["claim"])
                self.assertGreater(passes["sessionA"][lane]["days"], 0)
                # After the switch the stale owner rejects every lane and no lane
                # reads any history at all: `hook_calls=N panels=0`.
                self.assertEqual(0, passes["sessionB"][lane]["claim"])
                self.assertEqual(0, passes["sessionB"][lane]["days"])


if __name__ == "__main__":
    unittest.main()
