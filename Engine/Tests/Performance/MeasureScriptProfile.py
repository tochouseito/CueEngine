"""Script ごとの計測値と、計測を無効にした場合の同一処理の所要時間を比較する。"""

import argparse
import csv
import math
from pathlib import Path
import statistics

from MeasureManagedGc import capture_csv


def main():
    parser = argparse.ArgumentParser()
    for key in ("probe", "capture", "export", "output"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--repeat", type=int, default=6)
    args = parser.parse_args()
    args.output.mkdir(parents=True)
    expected = {"test.A.Update": 1024, "test.B.Update": 2048, "GC.test.A": 1, "GC.test.B": 1}
    groups = {name: [] for name in [*expected, "Profile.Enabled", "Profile.Disabled"]}
    for repeat in range(args.repeat):
        root = args.output / str(repeat + 1)
        data, log = capture_csv(args.probe, root, args.capture, args.export)
        if "bytes=36864000 reclaimed=24000 events=48000" not in log.read_text(encoding="utf-8"):
            raise ValueError(f"Unexpected totals: {log}")
        with data.open(encoding="utf-8", newline="") as source:
            rows = csv.DictReader(source)
            for row in rows:
                name = row["name"]
                if name not in groups:
                    continue
                if name in expected:
                    # TracyX は ZoneText と ZoneValue を一つの欄へ改行で連結する。引用符のない版にも対応する
                    fields = row["value"].splitlines()
                    if len(fields) == 1:
                        fields.append(next(rows)["name"])
                    if fields[0] != "instance." + name.removeprefix("GC.").split(".")[1] or \
                            int(fields[1].split()[0]) != expected[name]:
                        raise ValueError(f"Unexpected value: {row} {fields}")
                groups[name].append(int(row["exec_time_ns"]))
        for name, times in groups.items():
            if len(times) != (12000 if name in expected else 120) * (repeat + 1):
                raise ValueError(f"Missing samples: {name} {root}")
    with (args.output / "summary.csv").open("w", encoding="utf-8", newline="") as target:
        writer = csv.writer(target)
        writer.writerow(["name", "samples", "median_ns", "p95_ns", "max_ns"])
        for name, times in groups.items():
            times.sort()
            writer.writerow([name, len(times), statistics.median(times), times[math.ceil(len(times) * .95) - 1], max(times)])


if __name__ == "__main__":
    main()
