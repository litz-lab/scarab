"""Compare every deterministic pre-existing Scarab CSV field from two runs."""
import argparse
import csv
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("original", type=Path)
parser.add_argument("candidate", type=Path)
args = parser.parse_args()
ignored = {"SIM_HOST_WALL_SECONDS_value", "SIM_HOST_WALL_SECONDS_total_value"}


def counters(file):
    with file.open() as inp:
        return {(r[0], r[1].strip()): r[2].strip() for r in csv.reader(inp)
                if len(r) == 3 and r[0] not in ignored}


total = 0
for path in sorted(args.original.glob("*.stat.*.csv")):
    before = counters(path)
    after = counters(args.candidate / path.name)
    for key, value in before.items():
        if after.get(key) != value:
            raise SystemExit(f"{path.name} {key}: {value} -> {after.get(key)}")
    total += len(before)
if not total:
    raise SystemExit("No matching Scarab CSV fields")
print(f"{total} deterministic pre-existing fields match")
