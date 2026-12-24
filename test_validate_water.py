# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import json
import tempfile
import unittest
from pathlib import Path

from validate_water import validate


def row(**changes):
    value = {
        "schema": 1, "kind": "water", "epoch": "E1", "y": 1960, "d": 10, "id": "W0001", "gen": 1,
        "def": "water_treatment_small",
        "stock": {"processing_rate_m3_day": 0.0, "staffing": 10.0, "productivity": 1.0},
        "capacity": {"processing_rate_m3_day": 0.0, "staffing": 20.0, "productivity": 1.0},
        "unit": {"processing_rate_m3_day": 2, "staffing": 5, "productivity": 0},
        "samples": 2, "weight": 4.0, "complete_scan_weight": 4.0, "invalid_samples": 0,
        "complete": True, "partial": False,
    }
    for key, change in changes.items():
        if isinstance(change, dict) and isinstance(value.get(key), dict):
            value[key] = {**value[key], **change}
        else:
            value[key] = change
    return value


class WaterValidatorTests(unittest.TestCase):
    def validate_rows(self, rows):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "E1.jsonl"
            path.write_text("".join(json.dumps(value) + "\n" for value in rows), encoding="utf-8")
            return validate(path)

    def test_accepts_zero_realized_rate(self):
        self.assertEqual([], self.validate_rows([row()]))

    def test_rejects_quality_claim_and_wrong_kind(self):
        errors = self.validate_rows([row(kind="water_treatment", stock={"quality": 0.9})])
        self.assertTrue(any("kind" in error for error in errors))
        self.assertTrue(any("stock must hold exactly" in error for error in errors))

    def test_rejects_a_rate_capacity_and_a_foreign_unit(self):
        errors = self.validate_rows([row(capacity={"processing_rate_m3_day": 24.0},
                                         unit={"processing_rate_m3_day": 1})])
        self.assertTrue(any("no capacity" in error for error in errors))
        self.assertTrue(any("wrong unit" in error for error in errors))

    def test_rejects_partial_and_negative_rate(self):
        errors = self.validate_rows([row(complete=False, partial=True,
                                         stock={"processing_rate_m3_day": -1.0})])
        self.assertTrue(any("complete" in error for error in errors))
        self.assertTrue(any("processing_rate_m3_day must be" in error for error in errors))

    def test_rejects_duplicate_day(self):
        self.assertTrue(any("duplicate" in error for error in self.validate_rows([row(), row()])))

    def test_rejects_prohibited_claims_and_impossible_coverage(self):
        errors = self.validate_rows([row(current_quality=0.9, utilization=0.5,
                                         samples=0, weight=-1, invalid_samples=2)])
        self.assertTrue(any("unsupported fields" in error for error in errors))
        self.assertTrue(any("samples" in error for error in errors))
        self.assertTrue(any("weight" in error for error in errors))
        self.assertTrue(any("invalid_samples" in error for error in errors))

    def test_rejects_non_object_and_boolean_integers(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "E1.jsonl"
            path.write_text("[]\n", encoding="utf-8")
            self.assertTrue(any("JSON object" in error for error in validate(path)))
        errors = self.validate_rows([row(schema=True, invalid_samples=False)])
        self.assertTrue(any("schema" in error for error in errors))
        self.assertTrue(any("invalid_samples" in error for error in errors))
