# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Warehouse empty-lane culling, driven against the REAL renderer.

THE REQUEST.  "we need a way for storages to cull graphs for resources that are
not being stored.  Maybe we only show resources that have data in the displayed
range?"  A warehouse reserves a lane for every resource its definition can hold,
so a general-goods depot stocking two things drew those two plus thirty-odd flat
zero lines.

WHAT IS ASSERTED HERE
---------------------
  * the compiled self-test that ARMS culling at install passes - if it did not,
    the plugin would draw every lane exactly as before and nothing else would
    say so;
  * a warehouse shaped like the report loses its never-stocked lanes, BY NAME;
  * the same warehouse shows DIFFERENT lanes for different displayed ranges,
    which is the difference between this feature and a set chosen once when the
    panel opened;
  * an unobserved reading and a measured zero are distinguishable inputs, so the
    rule is choosing to treat them alike rather than being unable to tell;
  * and a range in which nothing was stored keeps every lane and reports the
    fallback, so the panel never draws an unexplained blank.

TWO-DIRECTIONAL PROOF
---------------------
A green harness proves nothing on its own.  For each of the two decisions the
rule makes, this file rebuilds the SAME harness against a mechanically mutated
copy of stats_render.cpp and asserts it goes RED:

    quantity > 0.0  ->  quantity >= 0.0     the flat-zero lane stops being culled
    if (kept == 0)  ->  if (false)          the never-hide-everything fallback goes

Each mutation is anchored on exact source text and the patch step asserts the
anchor matched once, so rewriting those lines breaks this file loudly instead of
silently reducing it to a test of nothing.

NOT VERIFIED HERE, and it needs the owner's eyes: whether the culled panel LOOKS
right - lane layout, the footer note's legibility, and the panel height once
lanes disappear.  The harness draws nothing.
"""

import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parent

HARNESS = "storage_cull_harness.cpp"

# Everything the real stats_render.cpp needs at link time.  The harness supplies
# stats_render.cpp by #include, so it is deliberately absent from this list.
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

CHECK_LINE = re.compile(r"^CHECK (?P<claim>\w+)=(?P<value>\d+)$")
VISIBLE_LINE = re.compile(
    r"^VISIBLE range=(?P<range>\w+) lanes=(?P<lanes>[\w,]*) "
    r"culled=(?P<culled>\d+) fell_back=(?P<fell_back>\d+)$"
)
RESULT_LINE = re.compile(r"^RESULT (?P<verdict>\w+) failures=(?P<failures>\d+)$")

# name -> (anchor, replacement).  Anchors are asserted to match exactly once.
MUTATIONS = {
    "measured_zero_stops_being_culled": (
        "        if (StorageViewValue(view, frame, resource, &quantity, &capacity) &&\n"
        "            quantity > 0.0)\n",
        "        if (StorageViewValue(view, frame, resource, &quantity, &capacity) &&\n"
        "            quantity >= 0.0)\n",
    ),
    "never_hide_everything_fallback_removed": (
        "    if (kept == 0)\n    {\n",
        "    if (false)\n    {\n",
    ),
}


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


class StorageCull(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.name != "nt":
            raise unittest.SkipTest("the renderer is Windows-only")
        cls.vcvars = find_vcvars()
        if cls.vcvars is None:
            raise RuntimeError("MSVC vcvars64.bat was not found; set VCVARS to its path")
        cls._directory = tempfile.TemporaryDirectory(prefix="storage-cull-")
        cls.workspace = pathlib.Path(cls._directory.name)
        cls.baseline = cls.build("baseline", ROOT)

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_directory"):
            cls._directory.cleanup()

    @classmethod
    def build(cls, name, source_directory):
        """Compile the harness.  `source_directory` supplies stats_render.cpp.

        The harness does `#include "stats_render.cpp"`, which C++ resolves
        relative to the INCLUDING file first, so dropping a patched copy beside a
        copy of the harness swaps the renderer without touching the repository.
        Everything else still comes from ROOT via /I.
        """
        directory = cls.workspace / name
        directory.mkdir(parents=True, exist_ok=True)
        executable = directory / "storage_cull_harness.exe"
        arguments = [
            "cl", "/nologo", "/std:c++17", "/EHsc", "/MT", "/W3",
            f"/I{ROOT}",
            f"/Fo{directory}\\", f"/Fd{directory}\\", f"/Fe{executable}",
            str(source_directory / HARNESS),
            *(str(ROOT / source) for source in HARNESS_SOURCES),
            "/link", "kernel32.lib", "user32.lib",
        ]
        script = directory / "build.cmd"
        script.write_text(
            "@echo off\n"
            f'call "{cls.vcvars}" >nul\n'
            "if errorlevel 1 exit /b 1\n"
            f"{subprocess.list2cmdline(arguments)}\n",
            encoding="ascii",
        )
        completed = subprocess.run(
            ["cmd.exe", "/d", "/c", str(script)],
            cwd=directory, capture_output=True, text=True, timeout=600,
        )
        if completed.returncode:
            raise RuntimeError(
                f"{name} harness compilation failed\n"
                f"stdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
            )
        return executable

    def build_mutation(self, name):
        anchor, replacement = MUTATIONS[name]
        directory = self.workspace / f"mutation-{name}"
        directory.mkdir(parents=True, exist_ok=True)
        original = (ROOT / "stats_render.cpp").read_text(encoding="utf-8")
        self.assertEqual(
            1,
            original.count(anchor),
            f"the mutation anchor for '{name}' no longer matches exactly once in "
            f"stats_render.cpp.  The culling rule was rewritten - re-anchor the "
            f"mutation rather than dropping it, or this file silently stops "
            f"proving the rule can be got wrong at all.",
        )
        (directory / "stats_render.cpp").write_text(
            original.replace(anchor, replacement), encoding="utf-8"
        )
        shutil.copyfile(ROOT / HARNESS, directory / HARNESS)
        return self.build(f"mutation-{name}", directory)

    def run_harness(self, executable):
        completed = subprocess.run(
            [str(executable)], capture_output=True, text=True, timeout=120
        )
        checks = {}
        visible = {}
        for line in completed.stdout.splitlines():
            check = CHECK_LINE.match(line.strip())
            if check:
                checks[check.group("claim")] = int(check.group("value"))
            seen = VISIBLE_LINE.match(line.strip())
            if seen:
                visible[seen.group("range")] = (
                    [lane for lane in seen.group("lanes").split(",") if lane],
                    int(seen.group("culled")),
                    bool(int(seen.group("fell_back"))),
                )
        return completed, checks, visible

    def test_the_compiled_self_test_that_arms_culling_passes(self):
        """If it fails, StatsRenderInstall leaves culling off and the warehouse
        panel is exactly as cluttered as it was before the feature."""
        completed, checks, _ = self.run_harness(self.baseline)
        detail = f"\nstdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
        self.assertEqual(1, checks.get("cull_selftest"), detail)

    def test_every_claim_the_harness_makes_holds(self):
        completed, checks, _ = self.run_harness(self.baseline)
        detail = f"\nstdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
        self.assertTrue(checks, f"harness reported no CHECK lines{detail}")
        for claim, value in sorted(checks.items()):
            self.assertEqual(1, value, f"claim '{claim}' failed{detail}")
        verdict = None
        for line in completed.stdout.splitlines():
            match = RESULT_LINE.match(line.strip())
            if match:
                verdict = match
        self.assertIsNotNone(verdict, f"harness printed no RESULT line{detail}")
        self.assertEqual("ok", verdict.group("verdict"), detail)
        self.assertEqual(0, completed.returncode, detail)

    def test_the_owners_warehouse_stops_drawing_lanes_it_never_stocked(self):
        """The report, by lane name: four of six resources go."""
        completed, _, visible = self.run_harness(self.baseline)
        detail = f"\nstdout:\n{completed.stdout}"
        lanes, culled, fell_back = visible["full"]
        self.assertEqual(["gravel", "boards"], lanes, detail)
        self.assertEqual(4, culled, detail)
        self.assertFalse(fell_back, detail)
        # "cement" is the one the rule judges rather than merely observes: it was
        # recorded on every day and every reading was zero.  If the owner wants
        # those lines back, this is the assertion that changes.
        self.assertNotIn("cement", lanes, detail)

    def test_the_visible_set_follows_the_displayed_range(self):
        """The whole point of "in the displayed range": one warehouse, two
        windows, two answers.  A set chosen when the panel opened cannot do this."""
        completed, _, visible = self.run_harness(self.baseline)
        detail = f"\nstdout:\n{completed.stdout}"
        self.assertEqual(["gravel"], visible["early"][0], detail)
        self.assertEqual(["boards"], visible["late"][0], detail)

    def test_a_range_with_nothing_stored_keeps_every_lane_and_says_so(self):
        """Culling everything would leave a graph area with no series and no
        explanation, which is a worse answer than the cluttered one."""
        completed, _, visible = self.run_harness(self.baseline)
        detail = f"\nstdout:\n{completed.stdout}"
        lanes, culled, fell_back = visible["barren"]
        self.assertEqual(6, len(lanes), detail)
        self.assertEqual(0, culled, detail)
        self.assertTrue(fell_back, detail)

    def test_each_decision_the_rule_makes_can_actually_turn_the_harness_red(self):
        for name in sorted(MUTATIONS):
            with self.subTest(mutation=name):
                completed, checks, _ = self.run_harness(self.build_mutation(name))
                detail = f"\nstdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
                self.assertNotEqual(
                    0,
                    completed.returncode,
                    f"'{name}' broke the culling rule and the harness still "
                    f"exited 0, so this suite would stay green while the "
                    f"warehouse panel hid the wrong lanes.{detail}",
                )
                self.assertIn(
                    0,
                    checks.values(),
                    f"'{name}' broke the culling rule and every claim still "
                    f"passed.{detail}",
                )


if __name__ == "__main__":
    unittest.main()
