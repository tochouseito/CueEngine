"""Capture and summarize the RotateCube script CPU baseline with TracyX CLI tools."""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import socket
import statistics
import subprocess
import time


COUNTS = (1, 100, 1000)
REPEATS = 3
TICKS = 600
ZONES = (
    "ScriptProbe.WorldUpdate",
    "ScriptSystem.Update",
    "ScriptSystem.DispatchUpdates",
    "Script.UpdateCallback",
)


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def unused_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def record(args, folder, count):
    folder.mkdir()
    port = unused_port()
    env = dict(os.environ, TRACY_PORT=str(port), TRACY_NO_EXIT="0")
    scene = folder / "scene.cuescene"
    trace = folder / "cpu.tracy"
    log = folder / "probe.log"

    options = ["--sparse"] if args.layout == "sparse" else []
    if args.rebuild:
        options.append("--rebuild")
    with log.open("wb") as output:
        probe = subprocess.Popen(
            [args.probe, args.module, args.scene, scene, str(count), *options],
            stdout=output,
            stderr=subprocess.STDOUT,
            env=env,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        try:
            deadline = time.monotonic() + 30
            while "READY" not in log.read_text(encoding="utf-8").splitlines():
                if probe.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"Probe was not ready. See {log}")
                time.sleep(0.05)
            with (folder / "capture.log").open("wb") as output_capture:
                subprocess.run(
                    [args.capture, "-o", trace, "-a", "127.0.0.1", "-p", str(port), "-s", "90"],
                    stdout=output_capture,
                    stderr=subprocess.STDOUT,
                    check=True,
                    timeout=100,
                )
            if probe.wait(timeout=10) or f"OK scripts={count} " not in log.read_text(encoding="utf-8"):
                raise RuntimeError(f"Probe did not finish successfully. See {log}")
        finally:
            if probe.poll() is None:
                probe.kill()
                probe.wait()

    values = {zone: [] for zone in ZONES}
    with (folder / "export.log").open("wb") as errors:
        with subprocess.Popen(
            [args.export, "-u", trace], stdout=subprocess.PIPE, stderr=errors, text=True, encoding="utf-8"
        ) as exporter:
            for row in csv.DictReader(exporter.stdout):
                zone = row["name"]
                if zone in values:
                    values[zone].append(int(row["exec_time_ns"]))
            if exporter.wait() != 0:
                raise RuntimeError(f"Tracy export failed. See {folder / 'export.log'}")
    for zone, samples in values.items():
        expected = TICKS * count if zone == "Script.UpdateCallback" else TICKS
        if len(samples) != expected or min(samples) < 0:
            raise RuntimeError(f"{zone}: expected {expected} complete events, found {len(samples)} in {trace}")
    # Script 用 PMR の確保と再構築回数。プロセス全体の常駐量とは別に集計する
    memory = {}
    for line in log.read_text(encoding="utf-8").splitlines():
        if line.startswith("schedule_builds="):
            memory = {field.split("=")[0]: int(field.split("=")[1]) for field in line.split()}
    if (args.layout or args.rebuild) and memory.get("schedule_builds") != (TICKS if args.rebuild else 0):
        raise RuntimeError(f"Missing or invalid schedule statistics in {log}")
    return values, sha256(scene), memory


def summarize(count, repeat, zone, samples):
    ordered = sorted(samples)

    def percentile(fraction):
        index = fraction * (len(ordered) - 1)
        low = int(index)
        high = min(low + 1, len(ordered) - 1)
        return ordered[low] + (ordered[high] - ordered[low]) * (index - low)

    return {
        "scripts": count, "run": repeat, "zone": zone, "samples": len(ordered),
        "min_ns": ordered[0], "mean_ns": round(statistics.fmean(ordered), 2),
        "p50_ns": round(percentile(0.5), 2), "p95_ns": round(percentile(0.95), 2), "max_ns": ordered[-1],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("probe", "module", "scene", "capture", "export", "output"):
        parser.add_argument(f"--{name}", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--layout", choices=("sparse", "dense"), help="100 or 1000 scripts on 1000 cubes")
    parser.add_argument("--rebuild", action="store_true", help="Force a schedule rebuild on every tick")
    args = parser.parse_args()
    counts = {"sparse": (100,), "dense": (1000,)}.get(args.layout, COUNTS)
    args.output.mkdir(parents=True)
    hashes = {}
    results = []
    memory_runs = []
    for count in counts:
        pooled = {zone: [] for zone in ZONES}
        for repeat in range(1, REPEATS + 1):
            folder = args.output / f"scripts-{count}-run-{repeat}"
            print(f"Capturing {count} scripts, run {repeat}/{REPEATS}", flush=True)
            values, scene_hash, memory = record(args, folder, count)
            memory_runs.append({"scripts": count, "run": repeat, **memory})
            if hashes.setdefault(count, scene_hash) != scene_hash:
                raise RuntimeError(f"Scene changed between runs for {count} scripts")
            for zone, samples in values.items():
                results.append(summarize(count, repeat, zone, samples))
                pooled[zone].extend(samples)
        results.extend(summarize(count, "pooled", zone, samples) for zone, samples in pooled.items())

    with (args.output / "summary.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(results[0]))
        writer.writeheader()
        writer.writerows(results)
    manifest = {
        "input_sha256": {name: sha256(getattr(args, name)) for name in ("probe", "module", "scene", "capture", "export")},
        "generated_scene_sha256": hashes,
        "scripts": counts,
        "layout": args.layout or "original",
        "force_rebuild": args.rebuild,
        "script_memory": memory_runs,
        "warmup_ticks": 120,
        "measured_ticks_per_run": TICKS,
        "delta_time_ns": 16666667,
        "runs_per_scene": REPEATS,
    }
    (args.output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
