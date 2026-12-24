#!/usr/bin/env python3
# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Reconcile M1 JSONL output with WRSR's interval statistics."""

from __future__ import annotations

import argparse
import glob
import json
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class GameRecord:
    year: int
    day: int
    quantity: float | None

    @property
    def ordinal(self) -> int:
        return self.year * 365 + self.day


def parse_game_records(path: Path, resource: str) -> list[GameRecord]:
    records: list[GameRecord] = []
    year = day = None
    quantity: float | None = None
    in_record = False
    in_produced = False
    produced_done = False

    def finish() -> None:
        if in_record and year is not None and day is not None:
            records.append(GameRecord(year, day, quantity))

    with path.open("r", encoding="utf-8-sig", errors="replace") as source:
        for raw in source:
            line = raw.strip()
            if line.startswith("$STAT_RECORD "):
                finish()
                year = day = None
                quantity = None
                in_record = True
                in_produced = False
                produced_done = False
            elif line.startswith("$STAT_CITY "):
                finish()
                in_record = False
                in_produced = False
            elif not in_record:
                continue
            elif line.startswith("$DATE_DAY ") and day is None:
                day = int(line.split()[1])
            elif line.startswith("$DATE_YEAR ") and year is None:
                year = int(line.split()[1])
            elif line == "$Resources_Produced" and not produced_done:
                in_produced = True
            elif in_produced and line == "$end":
                in_produced = False
                produced_done = True
            elif in_produced:
                fields = line.split()
                if len(fields) >= 2 and fields[0] == resource:
                    quantity = float(fields[1])
    finish()
    return records


def load_jsonl(paths: list[Path], resource: str) -> tuple[dict[str, dict[int, list[dict]]], int]:
    epochs: dict[str, dict[int, list[dict]]] = {}
    ignored = 0
    for path in paths:
        with path.open("r", encoding="utf-8-sig", errors="replace") as source:
            for raw in source:
                try:
                    row = json.loads(raw)
                    quantity = row.get("out", {}).get(resource)
                    if quantity is None or row.get("partial"):
                        ignored += 1
                        continue
                    ordinal = int(row["y"]) * 365 + int(row["d"])
                    epochs.setdefault(str(row["epoch"]), {}).setdefault(ordinal, []).append(row)
                except (json.JSONDecodeError, KeyError, TypeError, ValueError):
                    ignored += 1
    return epochs, ignored


def reconcile(
    records: list[GameRecord],
    epochs: dict[str, dict[int, list[dict]]],
    resource: str,
    expected_entities: int,
    tolerance: float,
) -> list[tuple[str, GameRecord, GameRecord, float, float, float, bool]]:
    results = []
    for epoch, days in epochs.items():
        leading_day = min(days) if days else None
        for previous, current in zip(records, records[1:]):
            if current.quantity is None or current.ordinal <= previous.ordinal:
                continue
            interval = range(previous.ordinal + 1, current.ordinal + 1)
            if leading_day is not None and leading_day in interval:
                continue
            if any(day not in days or len(days[day]) != expected_entities for day in interval):
                continue
            plugin = sum(
                float(row["out"][resource])
                for day in interval
                for row in days[day]
            )
            game = current.quantity
            error = abs(plugin - game) / abs(game) if game else abs(plugin - game)
            results.append((epoch, previous, current, plugin, game, error, error <= tolerance))
    return results


def expand_paths(patterns: list[str]) -> list[Path]:
    paths: list[Path] = []
    for pattern in patterns:
        matches = glob.glob(pattern)
        paths.extend(Path(match) for match in matches)
    return sorted(set(paths))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stats", required=True, type=Path, help="copied save's stats.ini")
    parser.add_argument("--jsonl", required=True, nargs="+", help="JSONL files or glob patterns")
    parser.add_argument("--resource", default="clothes")
    parser.add_argument("--expected-entities", type=int, default=2)
    parser.add_argument("--tolerance", type=float, default=0.05)
    args = parser.parse_args()

    paths = expand_paths(args.jsonl)
    if not paths:
        parser.error("--jsonl did not match any files")
    records = parse_game_records(args.stats, args.resource)
    epochs, ignored = load_jsonl(paths, args.resource)
    results = reconcile(records, epochs, args.resource, args.expected_entities, args.tolerance)

    print(f"game_records={len(records)} jsonl_files={len(paths)} epochs={len(epochs)} ignored_rows={ignored}")
    if not results:
        print("NOT_READY: no complete like-for-like statistics interval")
        return 2
    failed = False
    for epoch, previous, current, plugin, game, error, passed in results:
        status = "PASS" if passed else "FAIL"
        print(
            f"{status} epoch={epoch} window={previous.year}:{previous.day + 1}.."
            f"{current.year}:{current.day} plugin={plugin:.9g} game={game:.9g} "
            f"relative_error={error:.3%}"
        )
        failed |= not passed
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
