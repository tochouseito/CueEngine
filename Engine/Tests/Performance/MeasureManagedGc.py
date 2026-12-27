"""同一の GC 負荷を別プロセスで交互に走らせ、TracyX の Zone と Page 使用量を検査する。"""

import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import time

from MeasureNativeScriptCpu import unused_port


def creation_batches(rows):
    # 計時処理を個々の State に挿入せず、512 本分の同じ段階を Tick ごとに合計する
    batches = []
    for row in rows:
        name = row["name"]
        if not name.startswith("State."):
            continue
        phase = name[6:]
        if phase in ("Cold", "Reuse"):
            batches.append({"condition": phase})
        else:
            batches[-1].setdefault(phase, []).append(int(row["exec_time_ns"]))
    if not batches:
        return []
    if [b["condition"] for b in batches] != ["Cold"] * 12 + ["Reuse"] * 12:
        raise ValueError("Missing creation batches")
    output = []
    for batch in batches:
        condition = batch["condition"]
        values = {"condition": condition}
        for phase in ("Create", "Link", "DropLocal", "Collect", "Release"):
            times = batch.get(phase, [])
            expected = int(condition == "Cold") if phase == "Release" else 512
            if len(times) != expected:
                raise ValueError(f"Incomplete {condition} {phase}")
            values[phase + "_ns"] = sum(times)
        output.append(values)
    return output


def capture_csv(probe, folder, capture, export):
    folder.mkdir()
    port = unused_port()
    trace = folder / "cpu.tracy"
    log = folder / "probe.log"
    env = dict(os.environ, TRACY_PORT=str(port), TRACY_NO_EXIT="0")
    with log.open("wb") as output:
        process = subprocess.Popen([probe], stdout=output, stderr=subprocess.STDOUT, env=env,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            deadline = time.monotonic() + 25
            while "READY" not in log.read_text(encoding="utf-8").splitlines():
                if process.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"Probe not ready: {log}")
                time.sleep(0.04)
            with (folder / "capture.log").open("wb") as recorded:
                subprocess.run([capture, "-o", trace, "-a", "127.0.0.1", "-p", str(port), "-s", "60"],
                               stdout=recorded, stderr=subprocess.STDOUT, check=True, timeout=75)
            if process.wait(timeout=10):
                raise RuntimeError(f"Probe failed: {log}")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()

    data = folder / "samples.csv"
    with data.open("wb") as out:
        subprocess.run([export, "-u", "-p", trace], stdout=out, check=True, timeout=60)
    return data, log


def record(probe, folder, capture, export):
    data, log = capture_csv(probe, folder, capture, export)
    zones, plots = {}, {}
    with data.open(encoding="utf-8", newline="") as source:
        # テンプレートの各インスタンスは同じ名前でも別々の位置として出力される
        ordered = sorted(csv.DictReader(source), key=lambda row: int(row["ns_since_start"]))
        for row in ordered:
            name = row["name"]
            if name.startswith(("Pages.", "Process.PeakWorkingSet")):
                plots.setdefault(name, []).append(int(float(row["value"])))
            elif name.startswith(("GC.", "Update.")):
                zones.setdefault(name, []).append(int(row["exec_time_ns"]))

    phases = creation_batches(ordered)
    if phases:
        with (folder / "creation.csv").open("w", encoding="utf-8", newline="") as target:
            writer = csv.DictWriter(target, fieldnames=list(phases[0]))
            writer.writeheader()
            writer.writerows(phases)
    if len(zones["GC.Destroy"]) != 7 or len(zones["GC.InitialBurst"]) != 2:
        raise ValueError(f"Missing initial collection or destruction: {folder}")
    result, initial_gc = {}, iter(zones["GC.InitialBurst"])
    for line in log.read_text(encoding="utf-8").splitlines():
        if line == "READY":
            continue
        name, *fields = line.split()
        count, initial, peak, last, cached, final, allocations, working_set = map(int, fields)
        gc = zones["GC." + name]
        updates = zones["Update." + name]
        pages = plots["Pages." + name]
        if len(gc) != count or len(updates) != count or min(gc) < 0 or any(
                pause > update for pause, update in zip(gc, updates)):
            raise ValueError(f"Incomplete GC capture: {folder} {name}")
        if max(pages) != peak or pages[-2] != last or pages[-1] != final or final or last < cached:
            raise ValueError(f"Invalid memory accounting: {folder} {name}")
        if plots["Process.PeakWorkingSet"][len(result)] != working_set:
            raise ValueError(f"Missing working set sample: {folder} {name}")
        result[name] = dict(gc=gc, updates=updates, memory=(initial, peak, last, cached, final, allocations),
                            first=[next(initial_gc)] if name in ("Sparse", "Idle16") else [],
                            destroy=[zones["GC.Destroy"][len(result)]], working_set=[working_set])
    if set(result) != {"Short", "Live", "Burst", "Sparse", "Idle16", "Many", "Disable"}:
        raise ValueError(f"Missing GC scenario: {folder}")
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--probe", required=True, type=Path, nargs="+")
    parser.add_argument("--capture", required=True, type=Path)
    parser.add_argument("--export", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--repeat", type=int, default=4)
    args = parser.parse_args()
    tools = [path.resolve(strict=True) for path in [*args.probe, args.capture, args.export]]
    if args.repeat < 1 or len({p.stem for p in tools}) != len(tools):
        parser.error("Use distinct executable names and positive repeat")
    root = args.output.resolve()
    root.mkdir(parents=True)
    (root / "executables.json").write_text(json.dumps(
        {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in tools}, indent=2), encoding="utf-8")
    probes = tools[:-2]
    groups = {}
    for trial in range(args.repeat):
        for probe in probes:
            folder = root / f"{trial + 1}-{probe.stem}"
            for name, result in record(probe, folder, *tools[-2:]).items():
                group = groups.setdefault((probe.stem, name), dict(gc=[], updates=[], first=[], destroy=[],
                                                                   working_set=[], memory=result["memory"]))
                if group["memory"] != result["memory"]:
                    raise ValueError(f"Non-reproducible memory use: {folder} {name}")
                for key in ("gc", "updates", "first", "destroy", "working_set"):
                    group[key].extend(result[key])
            print(folder, flush=True)
        probes.reverse()

    # 各試行の最大値を平均せず全標本から算出する
    with (root / "summary.csv").open("w", encoding="utf-8", newline="") as out:
        writer = csv.writer(out)
        writer.writerow(["probe", "case", "samples", "median_ns", "p95_ns", "p99_ns", "max_ns",
                         "update_median_ns", "update_max_ns", "initial_B", "peak_B", "end_B",
                         "cached_B", "final_B", "allocations", "first_gc_max_ns", "destroy_max_ns",
                         "process_peak_B"])
        for (probe, name), result in groups.items():
            gc = sorted(result["gc"])
            n = len(gc)
            writer.writerow([probe, name, n, statistics.median(gc), gc[math.ceil(n * .95) - 1],
                             gc[math.ceil(n * .99) - 1], max(gc), statistics.median(result["updates"]),
                             max(result["updates"]), *result["memory"], max(result["first"], default=""),
                             max(result["destroy"]), max(result["working_set"])])


if __name__ == "__main__":
    main()
