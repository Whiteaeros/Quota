# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""The storage and station reporters must CLEAR save A's render rows at the seam.

FINDING AND ORIGINAL HARNESSES: WRSR-Terra-1 (branch seam-tests, c0c4908).

Terra-1 proved that the canonical save_switch_seam_harness does NOT verify the
storage and station reporter clears.  Patch out the
`ClearRender()` in storage_history.cpp's ReporterAdoptContext - or the
identical clear in station_history.cpp - and the seam harness stays GREEN, for
two compounding reasons:

  * it asserts "save B became visible", which stale save-A state satisfies just
    as well as a correct clear does; and
  * its VisibleDays-style accessors return empty regardless, so they never touch
    the stale object at all.

That is a blind spot in the test we were relying on, not a small one: the whole
point of that harness is the save seam, and this is the step of the seam where
the previous save's buildings are evicted.

Terra-1 wrote two per-lane harnesses that DO catch it, by asserting the
postcondition directly - `g_render.buildingCount == 0` - instead of inferring it
from something a stale snapshot also satisfies.  What it could not do was prove
the point mechanically: its two tests in test_save_switch_seam.py asserted that
the SEAM harness catches the mutation, which it does not, so they failed by
design and the finding lived only in a red test.

This file completes that work.  It uses the copy-and-patch mutation machinery
from test_compiled_selftests.py, so each lane gets a real two-directional proof:

    clear PRESENT  -> harness exits 0   (test_*_clears_save_a_render_rows)
    clear REMOVED  -> harness exits !=0 (test_*_mutation_is_actually_caught)

The mutation is anchored on the exact three-line clear sequence and the patch
step asserts the anchor matches EXACTLY ONCE, so moving or renaming the clear
breaks this test loudly instead of silently reducing it to a tautology.  Both
lanes' history files call `ClearRender()` twice, which is why the anchor is the
surrounding three-line block rather than the call alone.

Nothing here patches the checked-out sources: every mutation is written to a
copy in a temporary directory and compiled from there.
"""

import os
import pathlib
import re
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parent

# The exact clear, with the statements either side so the anchor cannot match
# the other ClearRender() in the same file.
REPORTER_CLEAR = (
    "    InterlockedIncrement(&g_renderSequence);\n"
    "    ClearRender();\n"
    "    g_render.archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);"
)
# The mutation: the clear removed, everything around it untouched.
REPORTER_CLEAR_REMOVED = (
    "    InterlockedIncrement(&g_renderSequence);\n"
    "    g_render.archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);"
)

LANES = {
    "storage": {
        "harness": "storage_reporter_clear_harness.cpp",
        "source": "storage_history.cpp",
    },
    "station": {
        "harness": "station_reporter_clear_harness.cpp",
        "source": "station_history.cpp",
    },
}

# Each harness #includes its lane's .cpp, so only the shared layers are compiled
# alongside it: persistence, and the binning arithmetic the storage span ring
# asks for its bucket width.
EXTRA_SOURCES = ("history_persistence.cpp", "history_binning.cpp",
                 "storage_span_ring.cpp")

COMPILE_FLAGS = ("/nologo", "/std:c++17", "/EHsc", "/MT", "/W3")

RESULT_LINE = re.compile(
    r"^REPORTER_CLEAR lane=(?P<lane>\w+) cleared=(?P<cleared>\d+) "
    r"adopted=(?P<adopted>\d+) building_count=(?P<count>-?\d+)$"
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


class ReporterClearSeam(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.name != "nt":
            raise unittest.SkipTest("the collectors are Windows-only")
        cls.vcvars = find_vcvars()
        if cls.vcvars is None:
            raise RuntimeError("MSVC vcvars64.bat was not found; set VCVARS to its path")
        cls._directory = tempfile.TemporaryDirectory(prefix="reporter-clear-")
        cls.workspace = pathlib.Path(cls._directory.name)

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_directory"):
            cls._directory.cleanup()

    def build(self, lane, name, source_directory):
        """Compile a lane harness.

        The harness does `#include "<lane>_history.cpp"`, which MSVC resolves
        relative to the including file first, so dropping a patched copy of the
        collector beside a copy of the harness swaps the collector without
        touching the repository.
        """
        directory = self.workspace / name
        directory.mkdir(parents=True, exist_ok=True)
        executable = directory / f"{name}.exe"
        arguments = [
            "cl", *COMPILE_FLAGS, f"/I{ROOT}",
            f"/Fo{directory}\\", f"/Fd{directory}\\", f"/Fe{executable}",
            str(source_directory / LANES[lane]["harness"]),
            *(str(ROOT / source) for source in EXTRA_SOURCES),
            "/link", "kernel32.lib",
        ]
        script = directory / "build.cmd"
        script.write_text(
            "@echo off\n"
            f'call "{self.vcvars}" >nul\n'
            "if errorlevel 1 exit /b 1\n"
            f"{subprocess.list2cmdline(arguments)}\n",
            encoding="ascii",
        )
        completed = subprocess.run(
            ["cmd.exe", "/d", "/c", str(script)],
            cwd=directory, capture_output=True, text=True, timeout=900,
        )
        if completed.returncode:
            raise RuntimeError(
                f"{name} compilation failed\nstdout:\n{completed.stdout}\n"
                f"stderr:\n{completed.stderr}"
            )
        return executable

    def mutate(self, lane):
        """Write a copy of the lane with its reporter clear removed."""
        source_name = LANES[lane]["source"]
        directory = self.workspace / f"mutation-{lane}"
        directory.mkdir(parents=True, exist_ok=True)
        original = (ROOT / source_name).read_text(encoding="utf-8")
        self.assertEqual(
            1,
            original.count(REPORTER_CLEAR),
            f"{source_name} no longer contains its reporter render clear in the "
            f"expected form. Update this anchor with the deliberate replacement "
            f"rather than deleting coverage - without a matching anchor this "
            f"test silently stops proving anything.",
        )
        (directory / source_name).write_text(
            original.replace(REPORTER_CLEAR, REPORTER_CLEAR_REMOVED),
            encoding="utf-8", newline="\n",
        )
        (directory / LANES[lane]["harness"]).write_text(
            (ROOT / LANES[lane]["harness"]).read_text(encoding="utf-8"),
            encoding="utf-8", newline="\n",
        )
        return directory

    def run_harness(self, executable):
        completed = subprocess.run(
            [str(executable)], capture_output=True, text=True, timeout=120
        )
        match = None
        for line in completed.stdout.splitlines():
            found = RESULT_LINE.match(line.strip())
            if found:
                match = found
        return completed, match

    def check_clear_present(self, lane):
        executable = self.build(lane, f"present-{lane}", ROOT)
        completed, match = self.run_harness(executable)
        detail = f"\nstdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
        self.assertIsNotNone(match, f"harness printed no result line{detail}")
        self.assertEqual(
            "1",
            match.group("cleared"),
            f"the {lane} reporter did NOT clear save A's render rows when "
            f"adopting save B's context. A panel drawn between adoption and "
            f"reseed would show the previous save's buildings.{detail}",
        )
        self.assertEqual(
            "1", match.group("adopted"), f"the {lane} reporter did not adopt "
            f"save B's load-state{detail}"
        )
        self.assertEqual(0, completed.returncode, detail)

    def check_mutation_caught(self, lane):
        executable = self.build(lane, f"mutated-{lane}", self.mutate(lane))
        completed, match = self.run_harness(executable)
        detail = f"\nstdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
        self.assertIsNotNone(match, f"mutated harness printed no result line{detail}")
        self.assertEqual(
            "0",
            match.group("cleared"),
            f"the {lane} reporter clear was REMOVED and the harness still "
            f"reported the rows cleared, so it is not actually testing the "
            f"clear. This is precisely the blind spot Terra-1 found in the "
            f"canonical seam harness.{detail}",
        )
        self.assertNotEqual(
            0,
            completed.returncode,
            f"the {lane} harness exited 0 with its reporter clear removed, so "
            f"the Python suite would stay green while the save seam leaked save "
            f"A's buildings into save B.{detail}",
        )

    def test_storage_reporter_clears_save_a_render_rows(self):
        self.check_clear_present("storage")

    def test_storage_missing_clear_is_actually_caught(self):
        self.check_mutation_caught("storage")

    def test_station_reporter_clears_save_a_render_rows(self):
        self.check_clear_present("station")

    def test_station_missing_clear_is_actually_caught(self):
        self.check_mutation_caught("station")


if __name__ == "__main__":
    unittest.main()
