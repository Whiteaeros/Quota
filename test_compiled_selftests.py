# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Every COMPILED self-test that gates plugin activation, run outside the game.

TsmPluginStart runs a chain of compiled self-tests and treats any false return
as fatal:

    stats M3 FAILED factory history parser/binning self-test
    plugin   stats started with 1 - inactive

Fail-closed is right, but it makes a bug in a self-test a TOTAL BLACKOUT bug
rather than a degraded-feature bug.  On 2026-07-31 the owner launched into
exactly that - no panels at all - and lost play time suspecting freshly
installed Workshop mods.

It reached them because this suite never touched those functions.  A commit was
deployed on "verified, 73 tests pass"; those were the PYTHON tests, and the only
new code in the commit was a compiled self-test that had never executed
anywhere.  Asserting on a proxy instead of on the object under test is what
shipped the blackout, so this file drives the object under test.

Bisected with this harness, the factory-lane regression was two commits older
than the one that got blamed:

    b4d2d78  m1_parser_chain=1   last good
    bbb6301  m1_parser_chain=0   first bad - accumulate-then-finalize binning
    eb15896  m1_parser_chain=0   the commit that got deployed and blamed

TWO-DIRECTIONAL PROOF
---------------------
A green harness proves nothing on its own: a harness that silently stopped
calling a self-test would be green too, and that is the same class of mistake as
the incident.  So for every self-test the harness reports, this file also
rebuilds the harness against a mechanically mutated copy of the source that
defines it - `return false;` inserted as the first statement - and asserts the
harness goes RED and NAMES that self-test.

The mutation is anchored on the function's signature and the patch step asserts
the anchor matched, so renaming or deleting a self-test breaks this test loudly
instead of silently reducing coverage to nothing.

Expected collateral is declared per mutation rather than ignored: five lanes
call HistoryPersistenceProjectionSelfTest as their own first statement,
M1HistoryParserSelfTest chains to the binning and load-fence tests, and the
lane binning tests chain to the shared HistoryBinningSelfTest.  Those
dependencies are asserted in both directions, so rewiring the chain shows up
here - including the case that matters most for shared code, where a lane
stops calling the shared self-test and quietly starts trusting arithmetic
nothing proves any more.

COST
----
Building the harness compiles the whole plugin as an executable.  setUpClass
compiles every translation unit once into a reusable object cache, so each
mutation recompiles only the single file it patched and relinks.  This is still
the slowest file in the suite by a wide margin.  That is the price of testing
the real thing; do not replace it with a faster proxy.
"""

import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parent

# Everything stats.cpp needs at link time.  The harness itself supplies
# stats.cpp by #include, so stats.cpp is deliberately absent - adding it would
# define every symbol twice.
HARNESS_SOURCES = (
    "stats_render.cpp",
    "stats_localization.cpp",
    "electricity_probe.cpp",
    "electricity_calibration.cpp",
    "history_persistence.cpp",
    "history_binning.cpp",
    "storage_history.cpp",
    "storage_span_ring.cpp",
    "storage_render.cpp",
    "station_history.cpp",
    "station_render.cpp",
    "vehicle_registry_probe.cpp",
    "mine_probe.cpp",
    "heat_probe.cpp",
    "heat_transaction_probe.cpp",
    "heat_history.cpp",
    "mine_history.cpp",
    "mine_render.cpp",
    "station_served_flow.cpp",
    "tsm_util.cpp",
    "water_history.cpp",
    "water_probe.cpp",
    "building_lane.cpp",
    "panel_families.cpp", "do_job_tickets.cpp",
    "stats_dashboard.cpp",
)

HARNESS = "selftest_harness.cpp"

RESULT_LINE = re.compile(r"^SELFTEST (?P<name>\w+)=(?P<value>\d+)$")

# Every self-test the harness reports, keyed by the name it prints.
#
#   source     - the file whose copy gets mutated to prove this name can go red
#   anchor     - the exact function-definition text the mutation is inserted
#                after; asserted to match exactly once, so a rename breaks this
#                test loudly
#   collateral - the OTHER reported names that must ALSO go red when this one is
#                mutated, because they call or chain to it
#
# m1_collector.h has no .cpp of its own: it is included by stats.cpp, which is
# included by the harness, and every function in it is static.  Mutating it
# therefore rebuilds the harness translation unit (see build_mutation).
SELF_TESTS = {
    "persistence_projection": {
        "source": "history_persistence.cpp",
        "anchor": "bool HistoryPersistenceProjectionSelfTest(void)\n{\n",
        "collateral": ("storage", "station", "mine", "heat", "water", "panels", "job_tickets"),
    },
    "history_binning": {
        "source": "history_binning.cpp",
        "anchor": "bool HistoryBinningSelfTest(void)\n{\n",
        # The factory lane chains to it; the other lanes will as they adopt
        # range binning, and each must be added here when it does.
        "collateral": ("m1_binning", "m1_parser_chain"),
    },
    "m1_binning": {
        "source": "m1_collector.h",
        "anchor": "static bool M1HistoryBinningSelfTest(void)\n{\n",
        "collateral": ("m1_parser_chain",),
    },
    "m1_load_fence": {
        "source": "m1_collector.h",
        "anchor": "static bool M1HistoryLoadFenceSelfTest(void)\n{\n",
        "collateral": ("m1_parser_chain",),
    },
    "m1_parser_chain": {
        "source": "m1_collector.h",
        "anchor": "static bool M1HistoryParserSelfTest(void)\n{\n",
        "collateral": (),
    },
    "storage": {
        "source": "storage_history.cpp",
        "anchor": "bool StorageHistorySelfTest(void)\n{\n",
        "collateral": (),
    },
    "storage_span": {
        "source": "storage_span_ring.cpp",
        "anchor": "bool StorageSpanRingSelfTest(void)\n{\n",
        # Its own translation unit because BOTH the storage and the station lane
        # call it.  Deliberately not collateral of either: they are separate
        # claims about separate structures, and this file proves each can go red
        # on its own.  If one ever starts calling another the "not a declared
        # dependency" assertion below is what will say so.
        "collateral": (),
    },
    "station": {
        "source": "station_history.cpp",
        "anchor": "bool StationHistorySelfTest(void)\n{\n",
        "collateral": (),
    },
    "water": {
        "source": "water_history.cpp",
        "anchor": "bool WaterHistorySelfTest(void)\n{\n",
        "collateral": (),
    },
    "panels": {
        "source": "building_lane.cpp",
        "anchor": "bool LaneSelfTest(const TsmHost* host, const LaneSpec* spec)\n{\n",
        "collateral": ("job_tickets",),
    },
    "job_tickets": {
        "source": "do_job_tickets.cpp",
        "anchor": "bool DoJobTicketsSelfTest(const TsmHost* host)\n{\n",
        "collateral": (),
    },
    "mine": {
        "source": "mine_history.cpp",
        "anchor": "bool MineHistorySelfTest(void)\n{\n",
        "collateral": (),
    },
    "mine_span": {
        "source": "mine_history.cpp",
        "anchor": "bool MineSpanRingSelfTest(void)\n{\n",
        # Same file as "mine" and deliberately not collateral of it: the two make
        # separate claims - that the collector integrates and gates correctly,
        # and that the binned history the panel draws matches the archive - and
        # each is proved able to go red on its own.
        "collateral": (),
    },
    "heat": {
        "source": "heat_history.cpp",
        "anchor": "bool HeatHistorySelfTest(void)\n{\n",
        "collateral": (),
    },
    "heat_span": {
        "source": "heat_history.cpp",
        "anchor": "bool HeatSpanRingSelfTest(void)\n{\n",
        # Same file as "heat" and deliberately not collateral of it: the two
        # make separate claims - that the collector attributes and gates
        # correctly, and that the binned history the panel draws matches the
        # archive (idle zeros averaged in, absent days absent) - and each is
        # proved able to go red on its own.
        "collateral": (),
    },
}

# Mutating m1_collector.h means recompiling the harness translation unit, which
# reaches it through this include chain.  MSVC resolves a quoted include
# relative to the INCLUDING file first, so dropping copies of all three beside
# the patched header redirects the chain without touching the repository.
# Everything else still comes from ROOT via /I.
HARNESS_TU_CHAIN = (HARNESS, "stats.cpp", "m1_collector.h")

COMPILE_FLAGS = ("/nologo", "/std:c++17", "/EHsc", "/MT", "/W3")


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


def object_name(source):
    return pathlib.Path(source).with_suffix(".obj").name


class CompiledSelfTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.name != "nt":
            raise unittest.SkipTest("the plugin and its collectors are Windows-only")
        cls.vcvars = find_vcvars()
        if cls.vcvars is None:
            raise RuntimeError("MSVC vcvars64.bat was not found; set VCVARS to its path")

        cls._directory = tempfile.TemporaryDirectory(prefix="compiled-selftests-")
        cls.workspace = pathlib.Path(cls._directory.name)

        # Compile every translation unit once.  Mutations reuse these objects
        # and recompile only the single file they patched.
        cls.objects = cls.workspace / "objects"
        cls.run_cl(
            cls.objects,
            [
                *COMPILE_FLAGS, "/MP", "/c", f"/I{ROOT}",
                f"/Fo{cls.objects}\\", f"/Fd{cls.objects}\\",
                str(ROOT / HARNESS),
                *(str(ROOT / source) for source in HARNESS_SOURCES),
            ],
            "baseline object build",
        )
        cls.baseline = cls.link(cls.workspace / "baseline", {})

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_directory"):
            cls._directory.cleanup()

    @classmethod
    def run_cl(cls, working_directory, arguments, label):
        """Run cl through vcvars.  Raises with the full output on failure."""
        working_directory.mkdir(parents=True, exist_ok=True)
        script = working_directory / "cl.cmd"
        script.write_text(
            "@echo off\n"
            f'call "{cls.vcvars}" >nul\n'
            "if errorlevel 1 exit /b 1\n"
            f"{subprocess.list2cmdline(['cl.exe', *arguments])}\n",
            encoding="ascii",
        )
        completed = subprocess.run(
            ["cmd.exe", "/d", "/c", str(script)],
            cwd=working_directory,
            capture_output=True,
            text=True,
            timeout=900,
        )
        if completed.returncode:
            raise RuntimeError(
                f"{label} failed\nstdout:\n{completed.stdout}\n"
                f"stderr:\n{completed.stderr}"
            )
        return completed

    @classmethod
    def link(cls, directory, replacements):
        """Link the harness from the object cache.

        `replacements` maps an object file name to a replacement object path,
        which is how a mutation swaps in its single recompiled translation unit
        without rebuilding the other twenty.
        """
        executable = directory / "selftest_harness.exe"
        objects = [
            str(replacements.get(object_name(source), cls.objects / object_name(source)))
            for source in (HARNESS, *HARNESS_SOURCES)
        ]
        cls.run_cl(
            directory,
            [*COMPILE_FLAGS, f"/Fe{executable}", *objects, "/link", "kernel32.lib", "user32.lib"],
            f"link {directory.name}",
        )
        return executable

    def build_mutation(self, name):
        """Rebuild the harness with `name`'s self-test forced to return false."""
        specification = SELF_TESTS[name]
        source = specification["source"]
        anchor = specification["anchor"]
        directory = self.workspace / f"mutation-{name}"
        directory.mkdir(parents=True, exist_ok=True)

        original = (ROOT / source).read_text(encoding="utf-8")
        self.assertEqual(
            1,
            original.count(anchor),
            f"the mutation anchor for '{name}' no longer matches exactly once in "
            f"{source}. The self-test was renamed, moved or deleted - fix the "
            f"anchor rather than dropping the mutation, or this file silently "
            f"stops proving that '{name}' can go red at all.",
        )
        (directory / source).write_text(
            original.replace(anchor, anchor + "    return false; // mutation\n"),
            encoding="utf-8",
        )

        if source == "m1_collector.h":
            # Static, and reached only through the harness translation unit, so
            # the whole include chain is redirected into the mutation directory
            # and the harness object is the one replaced.
            for member in HARNESS_TU_CHAIN:
                if member != source:
                    shutil.copyfile(ROOT / member, directory / member)
            recompiled = directory / HARNESS
            replaced = object_name(HARNESS)
        else:
            recompiled = directory / source
            replaced = object_name(source)

        self.run_cl(
            directory,
            [
                *COMPILE_FLAGS, "/c", f"/I{ROOT}",
                f"/Fo{directory}\\", f"/Fd{directory}\\", str(recompiled),
            ],
            f"mutation compile for {name}",
        )
        return self.link(directory, {replaced: directory / replaced})

    def run_harness(self, executable):
        completed = subprocess.run(
            [str(executable)], capture_output=True, text=True, timeout=120
        )
        results = {}
        for line in completed.stdout.splitlines():
            match = RESULT_LINE.match(line.strip())
            if match:
                results[match.group("name")] = int(match.group("value"))
        return completed, results

    def test_every_compiled_self_test_passes_so_the_plugin_would_activate(self):
        completed, results = self.run_harness(self.baseline)
        detail = f"\nstdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"

        # The reported names must be exactly the ones this file knows how to
        # prove can fail.  A self-test added to the harness without a mutation
        # entry is untested coverage that LOOKS like coverage, which is the
        # failure mode this file exists to prevent.
        self.assertEqual(
            sorted(SELF_TESTS), sorted(results), f"harness reported names{detail}"
        )
        for name in sorted(SELF_TESTS):
            self.assertEqual(
                1,
                results[name],
                f"compiled self-test '{name}' FAILED. In-game this stands the "
                f"whole plugin down at TsmPluginStart - a total blackout, not a "
                f"degraded feature.{detail}",
            )
        self.assertEqual(0, completed.returncode, f"harness exit code{detail}")

    def test_each_self_test_can_actually_turn_the_harness_red(self):
        for name in sorted(SELF_TESTS):
            with self.subTest(self_test=name):
                executable = self.build_mutation(name)
                completed, results = self.run_harness(executable)
                detail = f"\nstdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"

                self.assertEqual(
                    0,
                    results.get(name),
                    f"'{name}' was forced to return false and the harness still "
                    f"reported it passing, so the harness is not actually "
                    f"calling it.{detail}",
                )
                self.assertNotEqual(
                    0,
                    completed.returncode,
                    f"'{name}' failed but the harness exited 0, so the Python "
                    f"suite would stay green while the plugin blacked out "
                    f"in-game.{detail}",
                )

                # Everything the mutated self-test is NOT upstream of must be
                # unaffected, or one failure would be indistinguishable from a
                # broken build.
                expected_red = {name, *SELF_TESTS[name]["collateral"]}
                for other in sorted(SELF_TESTS):
                    if other in expected_red:
                        self.assertEqual(
                            0,
                            results.get(other),
                            f"'{other}' calls or chains to '{name}' and must go "
                            f"red with it.{detail}",
                        )
                    else:
                        self.assertEqual(
                            1,
                            results.get(other),
                            f"mutating '{name}' also took down '{other}', which "
                            f"is not a declared dependency of it.{detail}",
                        )


if __name__ == "__main__":
    unittest.main()
