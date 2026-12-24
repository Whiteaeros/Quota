# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import unittest

from validate_coverage import validate_epoch


def row(day, entity, ticks=1500, partial=False):
    return {
        "epoch": "e", "y": 1982, "d": day, "id": entity, "gen": 1,
        "def": "factory", "out": {"clothes": 1.0}, "in": {"fabric": 2.0},
        "workers": 70.0, "workers_needed": 80, "factor": 0.7,
        "completion": 1.0, "ticks": ticks, "partial": partial,
    }


class CoverageTests(unittest.TestCase):
    def test_accepts_consecutive_paired_days_after_leading_day(self):
        days = {
            day: [row(day, "F1", ticks), row(day, "F2", ticks)]
            for day, ticks in ((10, 800), (11, 1500), (12, 1490))
        }
        passed, detail = validate_epoch(days, 2)
        self.assertTrue(passed)
        self.assertIn("full_days=2", detail)

    def test_rejects_gap(self):
        days = {
            day: [row(day, "F1"), row(day, "F2")]
            for day in (10, 11, 13)
        }
        self.assertFalse(validate_epoch(days, 2)[0])

    def test_rejects_duplicate_or_missing_entity(self):
        days = {
            10: [row(10, "F1"), row(10, "F2")],
            11: [row(11, "F1"), row(11, "F1")],
        }
        self.assertFalse(validate_epoch(days, 2)[0])


if __name__ == "__main__":
    unittest.main()
