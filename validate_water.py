#!/usr/bin/env python3
# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Validate complete water/sewage treatment history rows."""

import argparse
import json
import math
from pathlib import Path


FIELDS = ("schema", "kind", "epoch", "y", "d", "id", "gen", "def", "stock", "capacity", "unit",
          "samples", "weight", "complete_scan_weight", "invalid_samples", "complete", "partial")
# metric -> unit kind (stats_render.h). In the row's `stock` map this is the day's average.
METRICS = {"processing_rate_m3_day": 2, "staffing": 5, "productivity": 0}


def number(value):
    return type(value) in (int, float) and math.isfinite(value) and value >= 0


def validate_row(row, line_number):
    errors = []
    prefix = f"line {line_number}"
    if not isinstance(row, dict):
        return [f"{prefix}: row must be a JSON object"]
    # Exactly these: the lane measures no quality, demand or capacity and may not claim any.
    unknown = set(row) - set(FIELDS)
    if unknown:
        errors.append(f"{prefix}: unsupported fields: {', '.join(sorted(unknown))}")
    if type(row.get("schema")) is not int or row.get("schema") != 1 or row.get("kind") != "water":
        errors.append(f"{prefix}: unsupported schema or kind")
    identity = row.get("id")
    if (not isinstance(identity, str) or len(identity) != 5 or identity[0] != "W" or
            not identity[1:].isdigit()):
        errors.append(f"{prefix}: invalid treatment identity")
    elif int(identity[1:]) <= 0:
        errors.append(f"{prefix}: treatment identity must be positive")
    epoch = row.get("epoch")
    if not isinstance(epoch, str) or not epoch or len(epoch) >= 64 or any(
            ord(value) < 32 or value in '"\\/:*?<>|' for value in epoch):
        errors.append(f"{prefix}: invalid epoch")
    if type(row.get("y")) is not int or row["y"] < 0:
        errors.append(f"{prefix}: invalid year")
    if type(row.get("d")) is not int or not 0 <= row["d"] < 365:
        errors.append(f"{prefix}: invalid day")
    if type(row.get("gen")) is not int or row["gen"] <= 0:
        errors.append(f"{prefix}: invalid generation")
    definition = row.get("def")
    if not isinstance(definition, str) or not definition or len(definition) >= 128 or any(
            ord(value) < 32 or value in '"\\' for value in definition):
        errors.append(f"{prefix}: invalid definition")
    maps = {name: row.get(name) for name in ("stock", "capacity", "unit")}
    for name, value in maps.items():
        if not isinstance(value, dict) or list(value) != list(METRICS):
            errors.append(f"{prefix}: {name} must hold exactly {', '.join(METRICS)}")
            maps[name] = {}
    for metric, unit in METRICS.items():
        if maps["stock"] and not number(maps["stock"][metric]):
            errors.append(f"{prefix}: {metric} must be finite and nonnegative")
        if maps["capacity"] and not number(maps["capacity"][metric]):
            errors.append(f"{prefix}: capacity of {metric} must be finite and nonnegative")
        if maps["unit"] and maps["unit"][metric] != unit:
            errors.append(f"{prefix}: wrong unit for {metric}")
    if maps["capacity"].get("processing_rate_m3_day", 0) != 0:
        errors.append(f"{prefix}: the processing rate has no capacity")
    if maps["capacity"].get("productivity", 1) != 1:
        errors.append(f"{prefix}: productivity is a share of 1")
    if row.get("complete") is not True or row.get("partial") is not False:
        errors.append(f"{prefix}: only complete rows are valid history")
    if type(row.get("samples")) is not int or row["samples"] <= 0:
        errors.append(f"{prefix}: samples must be positive")
    if not number(row.get("weight")) or not row["weight"]:
        errors.append(f"{prefix}: weight must be finite and positive")
    if row.get("complete_scan_weight") != row.get("weight"):
        errors.append(f"{prefix}: complete_scan_weight must equal weight")
    if type(row.get("invalid_samples")) is not int or row.get("invalid_samples") != 0:
        errors.append(f"{prefix}: invalid_samples must be zero")
    return errors


def validate(path):
    errors = []
    rows = 0
    seen = set()
    with Path(path).open("r", encoding="utf-8") as source:
        for line_number, line in enumerate(source, 1):
            if not line.strip():
                errors.append(f"line {line_number}: blank row")
                continue
            try:
                row = json.loads(line)
            except json.JSONDecodeError as error:
                errors.append(f"line {line_number}: invalid JSON: {error.msg}")
                continue
            errors.extend(validate_row(row, line_number))
            if not isinstance(row, dict):
                rows += 1
                continue
            key = (row.get("epoch"), row.get("y"), row.get("d"), row.get("id"), row.get("gen"))
            if key in seen:
                errors.append(f"line {line_number}: duplicate treatment day")
            seen.add(key)
            rows += 1
    if not rows:
        errors.append("no treatment rows")
    return errors


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("path")
    args = parser.parse_args()
    errors = validate(args.path)
    if errors:
        for error in errors:
            print(f"FAIL {error}")
        return 1
    print("PASS water treatment history")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
