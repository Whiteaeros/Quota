# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Span-adaptive x-axis date labels.

THE BUG. Once range binning shipped, the owner selected a Custom range of
21 June 1982 -> 16 March 1985 and got a continuous 2.7-year throughput line, the
feature working as built.  But the axis read:

    21 Jun        15 Jan        12 Aug        9 Mar

Three different years on screen and not one label saying which.  "15 Jan" could
be 1983, 1984 or 1985.  The label format was fixed - day + month, no year - no
matter how much time was drawn, so the axis became actively misleading at exactly
the moment long ranges started working.

THE FIX. Granularity is now chosen from the span (see time_axis_format.h):

    span <  365 days   "21 Jun"     day + month
    span <  3650 days  "Jun 1982"   month + year
    otherwise          "1982"       year only

The owner's range now reads `Jun 1982 / May 1983 / Apr 1984 / Mar 1985`.

WHAT THIS TEST CAN AND CANNOT PROVE
-----------------------------------
Mechanically verified here: threshold selection, the exact text of every label,
that no label exceeds the width its granularity claims, that the chosen tick
count leaves at least LABEL_GAP between adjacent labels at every axis width the
panels actually use (464 and 522 units) plus narrower probes and four DPI
scales, and that every label lands inside the axis once its alignment offset is
applied.

NOT verified here, and it needs the owner's eyes: whether it LOOKS right.  The
renderer has no text-measurement API - g_printLeftUnicode draws but cannot
measure - so label width is an ESTIMATE (7.0 units/char, deliberately generous,
calibrated from the 40-unit/6-char assumption the axis shipped with).  Overlap
is therefore proven against that estimate, not against pixels, and nothing here
draws anything.  If the real compact font is wider than the estimate, labels
could still crowd on the narrowest panel.

LOCALIZATION, disclosed and deliberately not fixed: the month abbreviations are
hardcoded English wide strings, exactly as before this change, so the axis is
English-only in both shipped languages.  Routing them through stats_localization
is mechanically small - 12 StatsTextId values, 12 strings per language in
stats_strings.ini, one indexed lookup - but it is not free:
  * it would couple time_axis_format.h to the localization layer, which needs
    host init, so this one-second unit test would need a stub or a seam;
  * the width model above is ASCII-calibrated and unmeasured.  Cyrillic
    abbreviations are the same character count but not necessarily the same
    advance, and overlap is the one failure mode we were told to avoid;
  * stats.ini currently forces `language = en` on purpose, because Russian
    rendering is not yet validated live - so localized month names would be
    strings nobody can see until that gate passes.
The sensible order is to localize this axis together with the Russian rendering
validation, when a real width check is possible.
"""

import os
import pathlib
import re
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parent

RESULT_LINE = re.compile(r"^RESULT (?P<verdict>\w+) failures=(?P<failures>\d+)$")
OWNER_TICK = re.compile(r"^OWNER_TICK (?P<tick>\d+) (?P<label>.+)$")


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


class TimeAxisLabels(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.name != "nt":
            raise unittest.SkipTest("the renderer is Windows-only")
        vcvars = find_vcvars()
        if vcvars is None:
            raise RuntimeError("MSVC vcvars64.bat was not found; set VCVARS to its path")
        cls._directory = tempfile.TemporaryDirectory(prefix="time-axis-")
        directory = pathlib.Path(cls._directory.name)
        cls.harness = directory / "time_axis_harness.exe"
        arguments = [
            "cl", "/nologo", "/std:c++17", "/EHsc", "/MT", "/W3",
            f"/I{ROOT}",
            f"/Fo{directory}\\", f"/Fd{directory}\\", f"/Fe{cls.harness}",
            str(ROOT / "time_axis_harness.cpp"),
            "/link", "kernel32.lib",
        ]
        script = directory / "build.cmd"
        script.write_text(
            "@echo off\n"
            f'call "{vcvars}" >nul\n'
            "if errorlevel 1 exit /b 1\n"
            f"{subprocess.list2cmdline(arguments)}\n",
            encoding="ascii",
        )
        completed = subprocess.run(
            ["cmd.exe", "/d", "/c", str(script)],
            cwd=directory, capture_output=True, text=True, timeout=300,
        )
        if completed.returncode:
            cls._directory.cleanup()
            raise RuntimeError(
                "time axis harness compilation failed\n"
                f"stdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
            )
        cls.completed = subprocess.run(
            [str(cls.harness)], capture_output=True, text=True, timeout=60,
            encoding="utf-8", errors="replace",
        )

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_directory"):
            cls._directory.cleanup()

    def test_all_label_and_no_overlap_assertions_hold(self):
        detail = (
            f"\nstdout:\n{self.completed.stdout}\nstderr:\n{self.completed.stderr}"
        )
        verdict = None
        for line in self.completed.stdout.splitlines():
            match = RESULT_LINE.match(line.strip())
            if match:
                verdict = match
        self.assertIsNotNone(verdict, f"harness printed no RESULT line{detail}")
        self.assertEqual("ok", verdict.group("verdict"), detail)
        self.assertEqual("0", verdict.group("failures"), detail)
        self.assertEqual(0, self.completed.returncode, detail)

    def test_the_owners_reported_range_now_names_a_year_on_every_tick(self):
        """The exact regression: 21 Jun 1982 -> 16 Mar 1985.

        Previously `21 Jun / 15 Jan / 12 Aug / 9 Mar` - three years, no year
        named anywhere.
        """
        labels = [
            match.group("label").strip()
            for match in (
                OWNER_TICK.match(line.strip())
                for line in self.completed.stdout.splitlines()
            )
            if match
        ]
        self.assertEqual(
            4, len(labels), f"expected 4 ticks, got {labels}\n{self.completed.stdout}"
        )
        for label in labels:
            self.assertRegex(
                label,
                r"^[A-Z][a-z]{2} 19\d\d$",
                f"tick label {label!r} does not read as 'Mon YYYY'; the owner's "
                f"complaint was that no label said which year it was",
            )
        # And it must still be the range they asked for, in order.
        self.assertEqual("Jun 1982", labels[0])
        self.assertEqual("Mar 1985", labels[-1])

    def test_short_ranges_keep_the_compact_day_and_month_form(self):
        """Below a year, every month name appears at most once, so the day is
        the useful precision and the old format is correct and compact."""
        self.assertIn("GRANULARITY span=30 -> 0", self.completed.stdout)
        self.assertIn("GRANULARITY span=364 -> 0", self.completed.stdout)


if __name__ == "__main__":
    unittest.main()
