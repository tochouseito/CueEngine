"""同じ CueRuntime のゲームで一括無効化と後続のページ返却を測る。"""
import argparse
import csv
import hashlib
import math
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import time

from MeasureNativeScriptCpu import unused_port


def prepare(game):
    # 元のゲームに上書きしない。大量の反復記述は試験用プロジェクトだけに展開する
    fixture = Path(__file__).with_name("ManagedDisable")
    game.mkdir(parents=True)
    source = game / "Source"
    source.mkdir()
    shutil.copy(fixture / "Disable.cueproj", game)
    for name in ("Driver.cs", "Play.cpp", "ScriptSources.cueide", "CMakeLists.txt"):
        shutil.copy(fixture / name, source)
    shutil.copytree(fixture / "Native", source / "Native")
    worker = (fixture / "Worker.cs.in").read_text(encoding="utf-8")
    worker = worker.replace("@cycles@", "\n        ".join(["CreateCycle();"] * 16))
    worker = worker.replace("@batches@", "\n            ".join(["Batch();"] * 32))
    (source / "Worker.cs").write_text(worker, encoding="utf-8", newline="\n")

    scenes = game / "Content" / "Scenes"
    scenes.mkdir(parents=True)
    lines = ["formatVersion=2", "sceneId=8d94c2b1-9b6a-435c-ade7-c01f473c3951", "name=Disable"]
    for i in range(-1, 512):
        kind = "Driver" if i < 0 else "Worker"
        key = f"script.6c78eb99-aee8-4602-9fba-{i+1:012d}"
        lines.extend(["", f"[object 9a00d731-7759-424c-9ade-{i+1:012d}]", f"name={kind}{i}", "active=true",
                      "transform.position=0,0,3", "transform.rotation=0,0,0,1", "transform.scale=1,1,1"])
        if i < 0:
            lines.extend(["camera.projection=perspective", "camera.fovYRadians=1.04719758",
                          "camera.near=0.100000001", "camera.far=1000"])
        lines.extend([f"{key}.typeId=probe.{kind}", f"{key}.schemaVersion=1", f"{key}.enabled=true"])
    (scenes / "Disable.cuescene").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def run(args, mode, policy, folder):
    game = args.project.resolve()
    development = game / "Build/Windows/x64/Development"
    # 旧版と新版を比較するときは両方とも分割返却を有効にし、同じシーンを渡す
    snapshot = args.compare[1 if policy == "After" else 0].resolve() if args.compare else None
    if mode == "Play":
        binaries = snapshot / "bin" if snapshot else args.build.resolve() / "bin/Development"
        module = snapshot / "DisableGame.dll" if snapshot else development / "Runtime/DisableGame.dll"
        command = [binaries / "DisablePlay.exe", binaries / "CuePlayHost.exe",
                   module, game / "Content/Scenes/Disable.cuescene", game / "Content"]
    else:
        command = [(snapshot or development) / "App/Disable.exe", "--frames", "320",
                   "--validation-report", folder / "validation.txt"]
    with (folder / "sha256.txt").open("w", encoding="utf-8") as hashes:
        for binary in (command[:3] if mode == "Play" else command[:1]):
            print(hashlib.sha256(binary.read_bytes()).hexdigest(), binary, file=hashes)
    port = str(unused_port())
    env = dict(os.environ, TRACY_PORT=port, TRACY_NO_EXIT="0", CUE_GC_LOG=str(folder / "memory.csv"))
    env.pop("CUE_GC_IMMEDIATE", None)
    if policy == "Sync":
        env["CUE_GC_IMMEDIATE"] = "1"
    trace = folder / "disable.tracy"
    with (folder / "run.log").open("wb") as log, (folder / "capture.log").open("wb") as output:
        process = subprocess.Popen(command, cwd=command[0].parent, env=env, stdout=log, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            time.sleep(0.35)
            capture = subprocess.Popen([args.capture, "-o", trace, "-a", "127.0.0.1", "-p", port, "-s", "45"],
                                       stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
            try:
                if process.wait(65) or capture.wait(10):
                    raise RuntimeError(f"Capture failed: {folder}")
            finally:
                if capture.poll() is None:
                    capture.kill()
                    capture.wait()
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    for flags, name in ((["-u", "-p"], "timing.csv"), (["-m"], "messages.csv")):
        with (folder / name).open("wb") as target:
            subprocess.run([args.export, *flags, trace], check=True, stdout=target, timeout=60)


def collect(folder, mode):
    # 開始時刻から無効化を包含する Update を探し、次の再有効化が始まる直前までを調べる
    zones = {f"ScriptSystem.{name}": [] for name in ("Update", "ReturnPages", "DeactivateChanged")}
    with (folder / "timing.csv").open(encoding="utf-8") as source:
        for row in csv.DictReader(source):
            if row["name"] in zones:
                zones[row["name"]].append((int(row["ns_since_start"]), int(row["exec_time_ns"])))
    changes = sorted(zones["ScriptSystem.DeactivateChanged"])
    updates = sorted(zones["ScriptSystem.Update"])
    with (folder / "memory.csv").open() as source:
        mem = {int(row["tick"]): {k: int(v) for k, v in row.items()} for row in csv.DictReader(source)}
    if len(changes) != 24 or len(mem) != 286 or mem[286]["disables"] != 6144 or mem[286]["enables"] != 6656:
        raise RuntimeError(f"Missing events: {folder}")
    if mode == "App":
        lines = (folder / "validation.txt").read_text(encoding="utf-8-sig").splitlines()
        data = dict(line.split("=", 1) for line in lines if "=" in line)
        if (int(data["completedSimulationTicks"]) < 286 or int(data["completedRenders"]) != 320
                or data["normalShutdown"] != "true" or data["staticRegistration"] != "true"):
            raise RuntimeError(f"Incomplete App: {folder}")
    messages = (folder / "messages.csv").read_text(encoding="utf-8", errors="replace").splitlines()
    sampled = [int(line.split(",")[0].split()[-1]) for line in messages if line.startswith("CueMem1 ")]
    if len(sampled) < 100 or not max(sampled):
        raise RuntimeError(f"Missing TracyX memory: {folder}")

    for n, (start, pause) in enumerate(changes[::2]):
        t = 75 + n * 15
        if mem[t + 1]["disables"] - mem[t]["disables"] != 512 or mem[t + 12]["enables"] - mem[t]["enables"] != 512:
            raise RuntimeError(f"Invalid callbacks: {folder}, tick {t}")
        index = next(i for i, (b, d) in enumerate(updates) if b <= start and start + pause <= b + d)
        if index < 2 or index + 10 >= len(updates):
            raise RuntimeError(f"Missing update: {folder}, tick {t}")
        returned = [d for b, d in zones["ScriptSystem.ReturnPages"] if updates[index][0] <= b < updates[index + 10][0]]
        if len(returned) != 10:
            raise RuntimeError(f"Missing return zones: {folder}, tick {t}")
        delta = [mem[t+i]["allocated"] - mem[t-1]["allocated"] for i in range(11)]
        # 旧版では 1 Page 32 個、新版では 64 個。512 本がそれぞれ 512 個を追加する
        if delta[0] not in (16 * 2**20, 32 * 2**20):
            raise RuntimeError(f"Unexpected heap size: {folder}, tick {t}")
        # 同じプロセスの同じイベントの直前と直後を比較し、起動時の常駐量の差を除く
        yield dict(tick=t, idle_ms=updates[index-2][1]/1e6, create_ms=updates[index-1][1]/1e6,
                   ws_delta_mib=(mem[t]["working"] - mem[t-1]["working"])/2**20,
                   private_delta_mib=(mem[t]["private"] - mem[t-1]["private"])/2**20,
                   pause_ms=pause/1e6, update_ms=updates[index][1]/1e6,
                   window_ms=max(d for _, d in updates[index:index+10])/1e6, return_ms=max(returned)/1e6,
                   peak_mib=delta[0]/2**20, next_mib=delta[1]/2**20, end_mib=delta[-1]/2**20,
                   recovered=next((i for i, b in enumerate(delta) if b == 0), 11),
                   ws_mib=mem[286]["peak"]/2**20, sampled_ws_mib=max(sampled)/2**20)


def write(path, rows):
    with path.open("w", newline="", encoding="utf-8") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest="action", required=True)
    actions.add_parser("prepare").add_argument("--project", type=Path, required=True)
    for name in ("capture", "analyze"):
        action = actions.add_parser(name)
        action.add_argument("--output", type=Path, required=True)
        action.add_argument("--repeat", type=int, default=4)
        if name == "capture":
            binaries = action.add_mutually_exclusive_group(required=True)
            binaries.add_argument("--build", type=Path)
            binaries.add_argument("--compare", type=Path, nargs=2, metavar=("BEFORE", "AFTER"))
            for flag in ("project", "capture", "export"):
                action.add_argument("--" + flag, type=Path, required=True)
    args = parser.parse_args()
    if args.action == "prepare":
        prepare(args.project)
        return
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    base = args.output.resolve()
    if args.action == "capture":
        base.mkdir(parents=True)
        compare = bool(args.compare)
    else:
        compare = (base / "1-Before-Play").is_dir()
    policies = ("Before", "After") if compare else ("Sync", "Budget")
    events = []
    for i in range(args.repeat):
        # 初回の起動コストが同じ条件だけに偏らないよう、順番を交互にする
        for mode in ("Play", "App"):
            for policy in (reversed(policies) if i % 2 else policies):
                folder = base / f"{i+1}-{policy}-{mode}"
                if args.action == "capture":
                    folder.mkdir()
                    run(args, mode, policy, folder)
                events.extend(dict(mode=mode, policy=policy, trial=i+1, **row) for row in collect(folder, mode))
    result = []
    for mode in ("Play", "App"):
        for policy in policies:
            rows = [r for r in events if r["mode"] == mode and r["policy"] == policy]
            record = dict(mode=mode, policy=policy, n=len(rows),
                          over_60fps_budget=sum(r["create_ms"] > 1000 / 60 for r in rows))
            for name in ("idle_ms", "create_ms", "pause_ms", "update_ms", "window_ms", "return_ms", "peak_mib",
                         "next_mib", "end_mib", "recovered", "ws_mib", "sampled_ws_mib", "ws_delta_mib",
                         "private_delta_mib"):
                values = sorted(row[name] for row in rows)
                record[name+"_median"] = statistics.median(values)
                record[name+"_p95"] = values[math.ceil(0.95 * len(values))-1]
                record[name+"_max"] = values[-1]
            result.append(record)
            print(mode, policy, "max creation tick (ms)", record["create_ms_max"],
                  "max deactivate (ms)", record["pause_ms_max"], "max recovery window (ms)", record["window_ms_max"])
    write(base / "events.csv", events)
    write(base / "summary.csv", result)


if __name__ == "__main__":
    main()
