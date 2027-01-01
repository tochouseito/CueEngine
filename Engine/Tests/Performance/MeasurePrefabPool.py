"""実際の PlayHost と Windows App で同じ出現列を流し、TracyX の更新区間と照合する。"""
import argparse
import bisect
import csv
import hashlib
import math
import os
from pathlib import Path
import statistics
import subprocess
import time

from MeasureNativeScriptCpu import unused_port


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def capture(args, host, load, mode, folder):
    folder.mkdir()
    game = args.project.resolve()
    build = args.build.resolve()
    binaries = game / "Build/Windows/x64/Development"
    if host == "Play":
        command = [build / "Engine/Tests/Development/CuePrefabLoadPlay.exe", build / "bin/Development/CuePlayHost.exe",
                   binaries / "Runtime/PrefabLoadGame.dll", game / "Content/Scenes/Start.cuescene", game / "Content",
                   "331a1000-a0b1-4c25-86d9-000000000000", "720"]
    else:
        command = [binaries / "App/PrefabLoad.exe", "--frames", "720", "--validation-report", folder / "validation.txt"]
    with (folder / "sha256.txt").open("w", encoding="utf-8") as hashes:
        for binary in command[:3 if host == "Play" else 1]:
            print(hashlib.sha256(binary.read_bytes()).hexdigest(), binary, file=hashes)
    port = str(unused_port())
    env = dict(os.environ, TRACY_PORT=port, TRACY_NO_EXIT="0", CUE_POOL_MODE=mode, CUE_POOL_LOAD=load,
               CUE_POOL_EVENTS=str(folder / "events.csv"))
    trace = folder / "run.tracy"
    with (folder / "game.log").open("wb") as game_log, (folder / "capture.log").open("wb") as log:
        process = subprocess.Popen(command, cwd=command[0].parent, env=env, stdout=game_log,
                                   stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        recorder = None
        try:
            time.sleep(0.35)
            recorder = subprocess.Popen([args.capture.resolve(), "-o", trace, "-a", "127.0.0.1", "-p", port,
                                         "-s", "45"], stdout=log, stderr=subprocess.STDOUT,
                                        creationflags=subprocess.CREATE_NO_WINDOW)
            check(process.wait(65) == 0 and recorder.wait(15) == 0, f"Host or capture failed in {folder}")
        finally:
            for child in [process, recorder]:
                if child and child.poll() is None:
                    child.kill()
                    child.wait()
    for flags, name in ((["-u", "-p", "-f", "GameSession.Update"], "zones.csv"), (["-m"], "messages.csv")):
        with (folder / name).open("wb") as output:
            subprocess.run([args.export.resolve(), *flags, trace], check=True, stdout=output, timeout=60)


def tick_samples(folder):
    # CPU Zone の外で採ったメモリを直前の同一更新へ対応させる。接続前の Tick は推定しない
    with (folder / "zones.csv").open(encoding="utf-8-sig") as stream:
        zones = sorted((int(r["ns_since_start"]), int(r["exec_time_ns"])) for r in csv.DictReader(stream)
                       if r["name"] == "GameSession.Update")
    starts = [start for start, _ in zones]
    ticks = {}
    last = -1
    with (folder / "messages.csv").open(encoding="utf-8-sig") as stream:
        for line in stream:
            if not line.startswith("CuePool1 "):
                continue
            message, stamp = line.rstrip().rsplit(",", 1)
            fields = message.split()[1:]
            row = {key: int(value) for key, value in zip(fields[::2], fields[1::2])}
            index = bisect.bisect_right(starts, int(stamp)) - 1
            if index == -1:
                continue
            check(index > last and row["tick"] not in ticks and int(stamp) >= sum(zones[index]),
                  "Unmatched TracyX zone or tick")
            last = index
            row["cpu_ns"] = zones[index][1]
            row["bytes"] = row["world"] + row["asset"] + row["script"]
            ticks[row["tick"]] = row
    check(ticks, f"Missing TracyX samples in {folder}")
    write_table(folder / "ticks.csv", list(ticks.values()))
    return ticks


def write_table(path, records):
    with path.open("w", encoding="utf-8", newline="") as stream:
        table = csv.DictWriter(stream, fieldnames=list(records[0]))
        table.writeheader()
        table.writerows(records)


def timing(values):
    ordered = sorted(values)
    return dict(samples=len(ordered), median_us=statistics.median(ordered) / 1000,
                p95_us=ordered[math.ceil(len(ordered) * 0.95) - 1] / 1000, max_us=ordered[-1] / 1000)


def summarize(ticks, start, stop):
    # stop は含めない。累計確保回数は区間直前からの差を取り、常駐量と混同しない
    rows = [ticks[i] for i in range(start, stop)]
    before = ticks[start - 1]
    result = timing([r["cpu_ns"] for r in rows])
    result.update(total_us=sum(r["cpu_ns"] for r in rows) / 1000,
                  allocations=rows[-1]["allocations"] - before["allocations"],
                  releases=rows[-1]["releases"] - before["releases"], peak_bytes=max(r["bytes"] for r in rows))
    return result


def collect(folder, host, load, mode):
    ticks = tick_samples(folder)
    if host == "App":
        report = dict(line.split("=", 1) for line in (folder / "validation.txt").read_text(
            encoding="utf-8-sig").splitlines() if "=" in line)
        check(report["normalShutdown"] == "true" and int(report["peakMeshCount"]) > 0 and
              int(report["meshCount"]) == 0, f"Invalid App render or shutdown in {folder}")
    interval = 1 if load == "High" else 6
    pooled = mode == "Pool"
    waves = {}
    with (folder / "events.csv").open() as stream:
        for row in csv.reader(stream):
            event = list(map(int, row))
            waves.setdefault(event[0], []).append(event)
    check(len(waves) == 3, "Incomplete Scene reloads")
    results = []
    steady = []
    recovered = []
    latencies = []
    for iteration, (begin, events) in enumerate(waves.items(), 1):
        _, ready, close, first, _, _, _, private, peak_ws = events[0]
        check(len(events) == 120 // interval and first == ready + 6, "Invalid emission count or preparation")
        seed = 331
        for i, (_, _, _, requested, born, ended, position, _, _) in enumerate(events):
            seed = (seed * 1664525 + 1013904223) & 0xffffffff
            check(position == seed and requested == first + i * interval and born >= requested and
                  ended == born + 18, "Seed, cadence or lifetime mismatch")
        waits = [e[4] - e[3] for e in events]
        latencies.extend(waits)
        final = ticks[close - 1]
        empty = ticks[close + 10]
        check(not (final["instances"] or final["used"] or final["pending"]), "Incomplete return")
        check(not (empty["instances"] or empty["used"] or empty["pending"] or empty["pools"]),
              "Live instances after Scene unload")
        recovered.append(empty["bytes"])
        capacity = 18 // interval + 1 if pooled else 0
        check(final["available"] == capacity and final["pools"] == int(pooled), "Wrong capacity after return")
        check(final["expansions"] == 0 and final["exhaustions"] == 0, "Unexpected expansion or exhaustion")
        peak = 0
        for t in range(first, close):
            sample = ticks[t]
            # 通常生成の破棄は次の境界で反映し、返却予約した個体は直ちに不可視になる
            expected = sum(e[4] <= t < e[5] + int(not pooled) for e in events)
            actual = sample["used"] if pooled else sample["instances"]
            check(actual == expected, f"Wrong active count at tick {t}: {actual} != {expected}")
            check(sample["used"] + sample["available"] + sample["pending"] == capacity, "Slot accounting mismatch")
            peak = max(peak, actual)
        # 初回生成・プール構築、遷移を除く定常発行、全発行から最後の返却回収までをそれぞれ残す
        steady.extend(ticks[t]["cpu_ns"] for t in range(first + 24, first + 120))
        for phase, start, stop in [("Prepare", begin, first), ("Steady", first + 24, first + 120),
                                   ("Wave", first, close)]:
            results.append(dict(host=host, load=load, mode=mode, cycle=iteration, phase=phase, wave_count=len(events),
                                issued=sum(start <= e[3] < stop for e in events),
                                appeared=sum(start <= e[4] < stop for e in events),
                                ready_ticks=ready - begin, wait_median=statistics.median(waits), wait_max=max(waits),
                                **summarize(ticks, start, stop), peak_active=peak, available=final["available"],
                                expansions=final["expansions"], exhaustions=final["exhaustions"],
                                after_bytes=empty["bytes"], private=private, peak_ws=peak_ws))
    # 初期化後に同じ Scene を繰り返しても管理領域の常駐量が増え続けていないことを確認する
    check(recovered[-1] <= recovered[0], f"Live bytes after Scene reloads in {folder}: {recovered}")
    windows = [r for r in results if r["phase"] == "Steady"]
    complete = [r for r in results if r["phase"] == "Wave"]
    # 非同期生成が定常窓の外に遅れて届くため、全件の回収を含む費用も同じ出現数で併記する
    wave_count = sum(r["appeared"] for r in complete)
    check(wave_count == 3 * (120 // interval), "Missing delayed appearances")
    wave_us = sum(r["total_us"] for r in complete)
    comparison = dict(host=host, load=load, mode=mode, **timing(steady),
                      issued=sum(r["issued"] for r in windows), appeared=sum(r["appeared"] for r in windows),
                      allocations=sum(r["allocations"] for r in windows),
                      peak_bytes=max(r["peak_bytes"] for r in windows),
                      after_1=recovered[0], after_2=recovered[1], after_3=recovered[2],
                      first_prepare_us=results[0]["total_us"], first_ready_ticks=results[0]["ready_ticks"],
                      wait_median=statistics.median(latencies), wait_max=max(latencies),
                      peak_ws=max(r["peak_ws"] for r in windows), wave_count=wave_count,
                      wave_us=wave_us, wave_us_per_pod=wave_us / wave_count,
                      wave_allocations=sum(r["allocations"] for r in complete),
                      wave_peak_bytes=max(r["peak_bytes"] for r in complete))
    return results, comparison


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--project", type=Path, required=True)
    parser.add_argument("--build", type=Path, default=Path("out/build/windows-vs2026"))
    parser.add_argument("--capture", type=Path)
    parser.add_argument("--export", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--analyze", action="store_true")
    parser.add_argument("--host", choices=["Play", "App"], nargs="+", default=["Play", "App"])
    parser.add_argument("--load", choices=["Small", "High"], nargs="+", default=["Small", "High"])
    parser.add_argument("--mode", choices=["Spawn", "Pool"], nargs="+", default=["Spawn", "Pool"])
    args = parser.parse_args()
    if not args.analyze and not (args.capture and args.export):
        parser.error("Capture requires --capture and --export")
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=True)
    rows = []
    comparisons = []
    for host in args.host:
        for load in args.load:
            for mode in args.mode:
                folder = root / f"{host}-{load}-{mode}"
                print(folder, flush=True)
                if not args.analyze:
                    capture(args, host, load, mode, folder)
                samples, comparison = collect(folder, host, load, mode)
                rows.extend(samples)
                comparisons.append(comparison)
    write_table(root / "summary.csv", rows)
    write_table(root / "comparison.csv", comparisons)


if __name__ == "__main__":
    main()
