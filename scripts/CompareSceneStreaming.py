"""TracyX が接続している共通のフレーム範囲だけで、Play の前後を比較する。"""

import csv
import math
import statistics
import sys
from pathlib import Path


def records(file):
    with file.open(encoding="utf-8-sig", newline="") as stream:
        yield from csv.DictReader(stream)


def measure(file):
    samples = {}
    for row in records(file):
        if row["name"] == "Frame.Update":
            frame = int(row["value"].split()[0])
            samples[frame] = int(row["exec_time_ns"]) / 1000
    asset, process = [], {}
    for row in records(file.with_name(file.name.replace("zones", "messages"))):
        field = row["MessageName"].split()
        if field[0] == "CueCpuMem1" and field[2] == "Asset":
            asset.append(list(map(int, field[3:])))
        if field[0] == "CueMem1":
            process[int(field[1])] = int(field[-1])
    if not samples or not asset or not process:
        raise ValueError(f"Missing TracyX samples in {file}")
    return samples, asset, process


def main(paths):
    groups = [[measure(file) for file in sorted(Path(path).glob("play-*.zones.csv"))] for path in paths]
    if len(groups) != 2 or not groups[0] or len(groups[0]) != len(groups[1]):
        raise ValueError("Pass two capture folders with the same number of successful trials")
    frames = set.intersection(*(set(row[0]) & set(row[2]) for group in groups for row in group))
    if not frames:
        raise ValueError("No common frame numbers")
    print(f"Frame.Update {min(frames)}..{max(frames)}, {len(frames)} frames/trial")
    print("folder,allocations,releases,peak_B,retained_B,last_live_B,resident_peak_MiB,median_us,p95_us")
    for path, group in zip(paths, groups):
        times = sorted(samples[i] for samples, _, _ in group for i in frames)
        peak = max(max(process[i] for i in frames) for _, _, process in group)
        last = [asset[-1] for _, asset, _ in group]
        print(path, *(max(row[i] for row in last) for i in [3, 4, 2, 1, 0]), round(peak / 2**20, 2),
              round(statistics.median(times), 3), times[math.ceil(len(times) * 0.95) - 1], sep=",")


if __name__ == "__main__":
    main(sys.argv[1:])
