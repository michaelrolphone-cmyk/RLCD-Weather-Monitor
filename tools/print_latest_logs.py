#!/usr/bin/env python3
"""Small helper for inspecting exported SD-card logs on a desktop."""
from __future__ import annotations

import argparse
import csv
import json
from pathlib import Path


def tail(path: Path, n: int) -> list[str]:
    if not path.exists():
        return []
    return path.read_text(errors="replace").splitlines()[-n:]


def main() -> None:
    parser = argparse.ArgumentParser(description="Inspect Castle Weather RLCD SD-card logs")
    parser.add_argument("sd_root", type=Path, help="Mounted SD card root or copied SD dump folder")
    parser.add_argument("--rows", type=int, default=5)
    args = parser.parse_args()

    root = args.sd_root
    snap = root / "weather" / "logs" / "forecast_snapshots.jsonl"
    hourly = root / "weather" / "ml" / "hourly_forecast_rows.csv"
    deltas = root / "weather" / "ml" / "forecast_deltas.csv"

    print("Latest forecast snapshots:")
    for line in tail(snap, args.rows):
        try:
            print(json.dumps(json.loads(line), indent=2))
        except json.JSONDecodeError:
            print(line)

    if hourly.exists():
        with hourly.open(newline="") as f:
            rows = list(csv.DictReader(f))[-args.rows:]
        print("\nLatest hourly forecast rows:")
        for row in rows:
            print(row)

    if deltas.exists():
        print("\nLatest forecast deltas:")
        for line in tail(deltas, args.rows + 1):
            print(line)


if __name__ == "__main__":
    main()
