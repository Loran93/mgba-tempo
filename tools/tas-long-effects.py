"""Compare the experimental long-effect filter on the same GBA replay."""
import argparse
import csv
import os
from pathlib import Path
import subprocess
import tempfile
from itertools import zip_longest


def compare(args, folder, speed, report):
    paths = []
    for mode in ("off", "on"):
        env = os.environ.copy()
        env["FF_AUDIO_DISABLE_LONG_REPEAT"] = "1" if mode == "off" else "0"
        path = folder / f"{speed}x-{mode}.csv"
        paths.append(path)
        with path.open("wb") as out:
            subprocess.run([args.check, args.game, args.movie, str(speed)],
                           env=env, stdout=out, check=True)
    total = changed = starts = 0
    with paths[0].open() as a, paths[1].open() as b:
        for x, y in zip_longest(csv.DictReader(a), csv.DictReader(b)):
            if not x or not y or any(x[k] != y[k] for k in ("frame", "speed", "keys", "checkpoint")):
                raise RuntimeError(f"Replay mismatch at {speed}x frame {total + 1}")
            total += 1
            if x != y:
                changed += 1
            if x["starts"] != y["starts"]:
                starts += 1
                report.writerow([speed, total, x["starts"], y["starts"]])
    print(f"{speed}x: {total} frames, {starts} with different starts, {changed} differing rows")
    if not total or (speed == 1 and changed):
        raise RuntimeError("Empty replay or unexpected change at normal speed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("check", "game", "movie"):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    args.check = args.check.resolve()
    folder = Path(tempfile.mkdtemp(prefix="TAS-long-", dir=".")).resolve()
    print(folder, flush=True)
    with (folder / "starts.csv").open("w", newline="") as out:
        report = csv.writer(out)
        report.writerow(["speed", "frame", "off", "on"])
        for speed in (1, 2, 4):
            compare(args, folder, speed, report)
