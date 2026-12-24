# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""The milestone-0.5 discovery logging stays gated, and the health lines stay out.

Measured on a real 6-hour session (tesmioloader-pre-phase1-20260802-2313.log,
367,376 lines / 70.3 MB), three families of call site were 81.4% of the entire
log:

    stats M0.5 (per-report census/evidence/identity)  268,825 lines  46.5 MB
    stats M3 ELECTRIC_RAW (uncalibrated probe dump)    30,874 lines   5.7 MB
    stats SERVEDFLOW station (per-station detail)      19,476 lines   5.1 MB
                                                      -------------------------
    gated                                             319,175 lines  57.3 MB
    what a player's session logs now                   48,201 lines  13.1 MB

The loader appends across sessions, so ungated this accumulates gigabytes over a
campaign and makes every bug report - ours included - harder to read.

This is a STATIC test: it reads the sources rather than running anything.  Its
job is to stop the gate eroding.  The failure it is built to catch is somebody
adding one more `Logf("stats M0.5 ...")` during a future RE push - the
Distribution Office work is expected to want exactly this instrumentation back -
and quietly restoring a 46 MB log for players.  It also asserts the opposite
direction: the periodic health lines must NOT be gated, because those are how
the owner's sessions get diagnosed and gating them would trade one problem for a
worse one.
"""

import pathlib
import re
import unittest


ROOT = pathlib.Path(__file__).resolve().parent

# One-shot, init-time M0.5 lines. Four lines per session, and they identify the
# build and say how to turn discovery back on, so they stay ungated.
ONE_SHOT_M05 = (
    "stats M0.5 invalid dispatcher_expect",
    "stats M0.5 discovery_logging=",
    "stats M0.5 registration type=",
    "stats M0.5 hooks installed",
)

# Periodic diagnostics that MUST stay ungated: one line per report each, and
# they are what makes a session diagnosable at all.
HEALTH_LINES = (
    "stats PERF ticks=",
    "stats M1 HEALTH",
    "stats HEAT HEALTH",
    "stats MINE HEALTH",
    "stats STORAGE_HEALTH",
    "stats STATION_HEALTH",
    "stats WATER_HEALTH",
    "stats PANEL_HEALTH",
    "stats M3 TRANSACTION_SHADOW",
    "stats M3 ELECTRIC_CAL_HEALTH",
    "stats SERVEDFLOW tick=",
)


def read(name):
    return (ROOT / name).read_text(encoding="utf-8")


class DiscoveryLoggingGate(unittest.TestCase):
    def test_every_periodic_m05_line_goes_through_the_gate(self):
        source = read("stats.cpp")
        ungated = [
            line.strip()
            for line in source.splitlines()
            if 'Logf("stats M0.5' in line
            and not any(one_shot in line for one_shot in ONE_SHOT_M05)
        ]
        self.assertEqual(
            [],
            ungated,
            "these 'stats M0.5' call sites bypass the discovery gate. Use "
            "LogDiscovery(...) instead of Logf(...), or add the line to "
            "ONE_SHOT_M05 if it really is emitted once per session. Ungated, "
            "this family alone was 46.5 MB of a single 6-hour session.",
        )
        # And the gate must still be doing something.
        self.assertGreater(source.count("LogDiscovery("), 10)

    def test_the_uncalibrated_electricity_dump_is_gated(self):
        source = read("stats.cpp")
        self.assertIn('LogDiscovery("stats M3 ELECTRIC_RAW', source)
        self.assertNotIn('Logf("stats M3 ELECTRIC_RAW', source)

    def test_the_per_station_servedflow_detail_is_gated(self):
        source = read("station_served_flow.cpp")
        # Both branches (resolved station, and the unsettled def="?" fallback).
        for marker in ('SERVEDFLOW station def=\\"%s\\"', 'SERVEDFLOW station def=\\"?\\"'):
            index = source.index(marker)
            preceding = source[:index]
            self.assertIn(
                "g_config.discoveryLogging",
                preceding[-400:],
                f"the {marker} call site is not behind g_config.discoveryLogging",
            )

    def test_the_servedflow_totals_are_not_gated_with_the_detail(self):
        """The rollup must stay correct when the detail is off.

        totServed/totAlight feed the ungated `SERVEDFLOW tick=` line. If they
        were ever moved inside the discoveryLogging branch, a player's log would
        report zero traffic rather than no detail - a wrong number, which is
        worse than a missing one.
        """
        source = read("station_served_flow.cpp")
        block = source[source.index('SERVEDFLOW station def=\\"%s\\"'):]
        block = block[: block.index("++stations;")]
        self.assertIn("totServed += served;", block)
        self.assertIn("totAlight += alight;", block)
        accumulation = block.index("totServed += served;")
        closing = block.index("}")
        self.assertLess(
            closing,
            accumulation,
            "totServed/totAlight are inside the discoveryLogging branch; the "
            "SERVEDFLOW tick= rollup would report zeroes when detail is off",
        )

    def test_health_lines_are_never_gated(self):
        sources = {
            name: read(name)
            for name in (
                "stats.cpp",
                "station_served_flow.cpp",
                "heat_history.cpp",
                "mine_history.cpp",
                "storage_history.cpp",
                "station_history.cpp",
                "water_history.cpp",
            )
        }
        for marker in HEALTH_LINES:
            with self.subTest(health_line=marker):
                found = False
                for name, source in sources.items():
                    for line in source.splitlines():
                        if marker in line and ("log(" in line or "Logf(" in line):
                            found = True
                            self.assertNotIn(
                                "LogDiscovery",
                                line,
                                f"{marker} in {name} was moved behind the "
                                f"discovery gate; health lines must survive so "
                                f"the owner's sessions stay diagnosable",
                            )
                self.assertTrue(found, f"{marker} emitter not found at all")

    def test_the_flag_ships_off_by_default(self):
        ini = read("stats.ini")
        match = re.search(r"^discovery_logging\s*=\s*(\d+)\s*$", ini, re.MULTILINE)
        self.assertIsNotNone(match, "[features] discovery_logging missing from stats.ini")
        self.assertEqual("0", match.group(1), "discovery logging must ship OFF")
        # The C++ default must agree with the shipped ini, so a missing ini key
        # cannot silently re-enable a 46 MB log.
        self.assertIn('ConfigDword("features", "discovery_logging", 0)', read("stats.cpp"))

    def test_the_instrumentation_is_gated_not_deleted(self):
        """The RE instrumentation must remain in the source.

        The Distribution Office work is expected to want it back; deleting it
        would mean rediscovering how to get it.
        """
        source = read("stats.cpp")
        for marker in (
            "stats M0.5 EVIDENCE",
            "stats M0.5 KNOWN_ANSWER",
            "stats M0.5 IDENTITY",
            "stats M0.5 FACTORY",
            "stats M0.5 type=",
            "stats M0.5 SAVE api=",
            "stats M3 ELECTRIC_RAW",
        ):
            with self.subTest(instrumentation=marker):
                self.assertIn(marker, source)


if __name__ == "__main__":
    unittest.main()
