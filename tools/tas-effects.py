"""Compare MP2K start counts and selected frame anchors across local TAS clips."""
import argparse
import collections
import concurrent.futures
import csv
import os
from pathlib import Path
import subprocess
import tempfile


def measure(check, game, folder, case, speed):
    replay = folder / case["tas"]
    first, last = int(case["first"]), int(case["last"])
    anchors = set(case["anchors"].split("|")) - {""}
    proc = subprocess.run([check, game, replay, str(speed)], check=True,
                          capture_output=True, text=True)
    rows = list(csv.DictReader(proc.stdout.splitlines()))
    if not 1 <= first <= last <= len(rows) or rows[-1]["checkpoint"] != "ok":
        raise ValueError(f"{replay}: invalid range or incomplete replay")
    window = rows[first - 1:last]
    starts = [(int(r["frame"]), v) for r in window for v in r["starts"].split("|") if v]
    if speed == 1 and (not starts or anchors - {v for _, v in starts}):
        raise ValueError(f"{replay}: missing reference events")
    return (collections.Counter(v for _, v in starts),
            [(frame, v) for frame, v in starts if v in anchors],
            sum(int(r["clipped"]) for r in window))


def compare(args, case):
    runs = [measure(args.check, args.game, args.folder, case, s) for s in (1, 2, 4)]
    counts, anchors, _ = runs[0]
    return [case["tas"], *(sum(r[0].values()) for r in runs),
            all(r[0] == counts for r in runs), all(r[1] == anchors for r in runs),
            *(r[2] for r in runs)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("check", "game", "folder"):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    args.check = args.check.resolve()
    with (args.folder / "cases.csv").open(encoding="utf-8-sig", newline="") as f:
        cases = list(csv.DictReader(f))
    if not cases:
        raise ValueError("No TAS clips in cases.csv")
    with concurrent.futures.ThreadPoolExecutor(min(os.cpu_count() or 1, 8)) as pool:
        results = list(pool.map(lambda c: compare(args, c), cases))
    path = Path(tempfile.mkdtemp(prefix="TAS-effects-", dir=".")) / "report.csv"
    with path.open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["tas", "1x", "2x", "4x", "same_events", "same_anchors",
                    "clipped_1x", "clipped_2x", "clipped_4x"])
        w.writerows(results)
    print(path.resolve())
    return int(any(not row[4] or not row[5] for row in results))


if __name__ == "__main__":
    raise SystemExit(main())
