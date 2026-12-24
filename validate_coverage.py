#!/usr/bin/env python3
# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Validate deterministic M1 row coverage and day boundaries."""

from __future__ import annotations

import argparse
import glob
import json
import math
from collections import Counter
from pathlib import Path


REQUIRED = {
    "epoch", "y", "d", "id", "gen", "def", "out", "in", "workers",
    "workers_needed", "factor", "completion", "ticks", "partial",
}


def load_rows(patterns: list[str]) -> dict[str, dict[int, list[dict]]]:
    epochs: dict[str, dict[int, list[dict]]] = {}
    for pattern in patterns:
        for name in glob.glob(pattern):
            with Path(name).open("r", encoding="utf-8-sig", errors="replace") as source:
                for line_number, raw in enumerate(source, 1):
                    try:
                        row = json.loads(raw)
                    except json.JSONDecodeError as error:
                        raise ValueError(f"{name}:{line_number}: invalid JSON: {error}") from error
                    missing = REQUIRED - row.keys()
                    if missing:
                        raise ValueError(f"{name}:{line_number}: missing {sorted(missing)}")
                    ordinal = int(row["y"]) * 365 + int(row["d"])
                    epochs.setdefault(str(row["epoch"]), {}).setdefault(ordinal, []).append(row)
    return epochs


def row_values_are_valid(row: dict) -> bool:
    scalars = (row["workers"], row["workers_needed"], row["factor"],
               row["completion"], row["ticks"])
    quantities = list(row["out"].values()) + list(row["in"].values())
    return (
        all(isinstance(value, (int, float)) and math.isfinite(value) for value in scalars + tuple(quantities))
        and row["ticks"] > 0
        and all(value >= 0 for value in quantities)
    )


def validate_epoch(days: dict[int, list[dict]], expected_entities: int) -> tuple[bool, str]:
    if len(days) < 2:
        return False, "fewer than two observed days"
    observed = sorted(days)
    leading = observed[0]
    full_days = [day for day in observed if day != leading and not any(row["partial"] for row in days[day])]
    if not full_days:
        return False, "no full days after the leading epoch day"
    expected_range = list(range(full_days[0], full_days[-1] + 1))
    if full_days != expected_range:
        return False, "gap in full-day sequence"

    entity_sets = Counter(tuple(sorted(row["id"] for row in days[day])) for day in full_days)
    expected_ids, _ = entity_sets.most_common(1)[0]
    if len(expected_ids) != expected_entities or len(set(expected_ids)) != expected_entities:
        return False, f"expected {expected_entities} unique entities, got {expected_ids}"

    tick_values = []
    for day in full_days:
        rows = days[day]
        ids = tuple(sorted(row["id"] for row in rows))
        if ids != expected_ids or len(rows) != expected_entities:
            return False, f"day {day}: entity coverage {ids}, expected {expected_ids}"
        if not all(row_values_are_valid(row) for row in rows):
            return False, f"day {day}: invalid scalar or quantity"
        ticks = {int(row["ticks"]) for row in rows}
        if len(ticks) != 1:
            return False, f"day {day}: mismatched ticks {sorted(ticks)}"
        tick_values.extend(ticks)

    return True, (
        f"full_days={len(full_days)} rows={len(full_days) * expected_entities} "
        f"entities={','.join(expected_ids)} ticks={min(tick_values)}..{max(tick_values)} "
        f"leading_day_excluded={leading}"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--jsonl", required=True, nargs="+", help="JSONL files or glob patterns")
    parser.add_argument("--expected-entities", type=int, default=2)
    args = parser.parse_args()

    try:
        epochs = load_rows(args.jsonl)
    except ValueError as error:
        print(f"FAIL {error}")
        return 1
    if not epochs:
        print("NOT_READY: no JSONL rows")
        return 2

    failed = False
    validated = 0
    for epoch, days in sorted(epochs.items()):
        passed, detail = validate_epoch(days, args.expected_entities)
        status = "PASS" if passed else "SKIP" if len(days) < 2 else "FAIL"
        print(f"{status} epoch={epoch} {detail}")
        failed |= status == "FAIL"
        validated += status == "PASS"
    if not validated:
        print("NOT_READY: no epoch had enough complete coverage")
        return 2
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
