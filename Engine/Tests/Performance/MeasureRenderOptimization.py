"""Run repeatable CueEngine render profiles and join TracyX samples by CueEngine frame number."""

import argparse
from collections import defaultdict
import csv
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import time

from MeasureNativeScriptCpu import sha256, unused_port


WORK = re.compile(
    r"SceneWork frame (\d+) mode (OFF|CPU|SECTION|MESHLET) indirect (CPU|GPU) "
    r"prepare_us (\d+) indirect_us (\d+) upload_bytes (\d+)"
)
CANDIDATES = re.compile(r"DrawCandidates (Scene View|Game View) frame (\d+) mode (OFF|CPU|SECTION|MESHLET) (\d+) -> (\d+)")
TRIANGLES = re.compile(r"SceneTriangles (Scene View|Game View) frame (\d+) (\d+)")
GPU = re.compile(r"GPU (.+) frame (\d+) ([\d.]+) ms")
INDIRECT = ("ResetBatches", "CountBatches", "PrefixBatches", "FillBatches", "EmitCommands")
DEFAULT_SCENES = ("BistroExterior", "Bunny", "Dragon")
DEFAULT_PROFILES = ("off", "cpu", "section", "delta", "cpu-indirect", "lod", "occlusion", "clustered")


def run_capture(args, folder, scene, profile):
    folder.mkdir(exist_ok=False)
    port = unused_port()
    trace = folder / "render.tracy"
    log = folder / "probe.log"
    env = dict(os.environ, TRACY_PORT=str(port), TRACY_NO_EXIT="0")
    capture_mode = "capture-refresh" if args.refresh_snapshot else "capture"
    with log.open("wb") as output:
        probe = subprocess.Popen(
            [args.probe, args.project, f"Scenes/{scene}.cuescene", profile, str(args.frames), str(args.lights), capture_mode],
            stdout=output,
            stderr=subprocess.STDOUT,
            env=env,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        try:
            deadline = time.monotonic() + 60
            while "READY" not in log.read_text(encoding="utf-8").splitlines():
                if probe.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"Probe was not ready. See {log}")
                time.sleep(0.05)
            with (folder / "capture.log").open("wb") as capture_log:
                subprocess.run(
                    [args.capture, "-o", trace, "-a", "127.0.0.1", "-p", str(port), "-s", "100"],
                    stdout=capture_log,
                    stderr=subprocess.STDOUT,
                    check=True,
                    timeout=110,
                )
            if probe.wait(timeout=15) != 0:
                raise RuntimeError(f"Probe failed. See {log}")
        finally:
            if probe.poll() is None:
                probe.kill()
                probe.wait()

    log_text = log.read_text(encoding="utf-8")
    warmup = re.search(r"warmup=(\d+) samples=", log_text)
    if warmup is None:
        raise RuntimeError(f"Sample window not found in {log}")
    messages = folder / "messages.csv"
    with messages.open("wb") as output, (folder / "export.log").open("wb") as errors:
        subprocess.run([args.export, "-m", trace], stdout=output, stderr=errors, check=True, timeout=45)
    results = summarize(messages, int(warmup.group(1)), args.frames, profile)
    results["log"] = log_text.splitlines()
    return results


def stats(values):
    ordered = sorted(values)
    if not ordered:
        return {"samples": 0}
    rank = (len(ordered) - 1) * 0.95
    index = int(rank)
    next_value = ordered[min(index + 1, len(ordered) - 1)]
    return {
        "samples": len(ordered),
        "min": ordered[0],
        "p50": round(statistics.median(ordered), 4),
        "p95": round(ordered[index] + (next_value - ordered[index]) * (rank - index), 4),
        "max": ordered[-1],
    }


def summarize(path, warmup, count, profile):
    work = {}
    candidates = defaultdict(dict)
    triangles = defaultdict(dict)
    gpu = defaultdict(dict)
    frames = range(warmup + 1, warmup + count + 1)
    with path.open(encoding="utf-8-sig", newline="") as stream:
        for row in csv.DictReader(stream):
            message = row["MessageName"]
            if match := WORK.fullmatch(message):
                frame, _, _, *metrics = match.groups()
                work[int(frame)] = tuple(map(int, metrics))
            elif match := CANDIDATES.fullmatch(message):
                view, frame, mode, before, after = match.groups()
                candidates[view][int(frame)] = (mode, int(before), int(after))
            elif match := TRIANGLES.fullmatch(message):
                view, frame, total = match.groups()
                triangles[view][int(frame)] = int(total)
            elif match := GPU.fullmatch(message):
                name, frame, duration = match.groups()
                gpu[int(frame)][name] = float(duration)

    required_views = ("Scene View", "Game View") if profile == "switch" else ("Game View",)
    results = {"frames": count, "views": {}}
    selected_work = [work[frame] for frame in frames if frame in work]
    if len(selected_work) != count:
        raise RuntimeError(f"Got {len(selected_work)} of {count} scene work records in {path}")
    for index, name in enumerate(("prepare_us", "cpu_indirect_us", "upload_bytes")):
        results[name] = stats([sample[index] for sample in selected_work])
    for view in required_views:
        prefix = "Secondary." if profile == "switch" and view == "Game View" else ""
        view_samples = [(frame, candidates[view][frame]) for frame in frames if frame in candidates[view]]
        if len(view_samples) != count:
            raise RuntimeError(f"{view}: got {len(view_samples)} of {count} candidate records in {path}")
        results["views"][view] = {}
        for mode in sorted({sample[0] for _, sample in view_samples}):
            items = [(frame, before, after) for frame, (label, before, after) in view_samples if label == mode]
            periods = [gpu[frame] for frame, _, _ in items if frame in gpu]
            mesh_key = prefix + "MeshPass"
            cluster_key = prefix + "Scene.ClusterLights"
            indirect_keys = [f"{prefix}Scene.{name}" for name in INDIRECT]
            meshes = [passes[mesh_key] for passes in periods if mesh_key in passes]
            triangle_samples = [triangles[view][frame] for frame, _, _ in items if frame in triangles[view]]
            if len(meshes) != len(items) or len(triangle_samples) != len(items):
                raise RuntimeError(f"{view} {mode}: incomplete GPU mesh or triangle records in {path}")
            results["views"][view][mode] = {
                "candidates_before": stats([before for _, before, _ in items]),
                "candidates_after": stats([after for _, _, after in items]),
                "triangles": stats(triangle_samples),
                "mesh_gpu_ms": stats(meshes),
                "cluster_gpu_ms": stats([passes[cluster_key] for passes in periods if cluster_key in passes]),
                "indirect_gpu_ms": stats([sum(passes[key] for key in indirect_keys)
                                          for passes in periods if all(key in passes for key in indirect_keys)]),
            }
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("probe", "project", "capture", "export", "output"):
        parser.add_argument(f"--{name}", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--scenes", nargs="+", default=DEFAULT_SCENES)
    parser.add_argument("--profiles", nargs="+", choices=(*DEFAULT_PROFILES, "meshlet", "switch"), default=DEFAULT_PROFILES)
    parser.add_argument("--frames", type=int, default=240)
    parser.add_argument("--lights", type=int, default=0)
    parser.add_argument("--repeats", type=int, default=1)
    parser.add_argument("--refresh-snapshot", action="store_true", help="Rebuild the Editor render snapshot every frame")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    results = {
        "probe_sha256": sha256(args.probe),
        "project_sha256": sha256(args.project),
        "sample_frames": args.frames,
        "extra_lights": args.lights,
        "refresh_snapshot": args.refresh_snapshot,
        "runs": {},
    }
    summary = args.output / "summary.json"
    for repeat in range(args.repeats):
        # 交互の実行順で前の試行の GPU 温度や Cache の影響を一方向に固定しない
        for scene in args.scenes:
            profiles = args.profiles if repeat % 2 == 0 else reversed(args.profiles)
            for profile in profiles:
                key = f"{scene}-{profile}-{repeat + 1}"
                print(f"Capturing {key}", flush=True)
                results["runs"][key] = run_capture(args, args.output / key, scene, profile)
                summary.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print(summary)


if __name__ == "__main__":
    main()
