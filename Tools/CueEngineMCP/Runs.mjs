import { spawn } from "node:child_process";
import { randomUUID } from "node:crypto";
import { once } from "node:events";
import { closeSync, existsSync, fstatSync, mkdirSync, openSync, readFileSync, readSync,
    renameSync, unlinkSync, writeFileSync, writeSync } from "node:fs";
import { join } from "node:path";

import { build_command, check_selection, engine_inputs, registered_tests, root,
    test_command, test_results } from "./Engine.mjs";

function directory_for(base, id)
{
    if (!/^[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}$/.test(id))
    {
        throw new Error("invalid_run_id");
    }
    const directory = join(base, id);
    if (!existsSync(join(directory, "status.json")))
    {
        throw new Error("unknown_run: 実行 ID がありません");
    }
    return directory;
}

// 読み取り側から途中の JSON が見えないように同じディレクトリで置換する
function publish(directory, state)
{
    const temporary = join(directory, "next.json");
    writeFileSync(temporary, JSON.stringify(state));
    // Windows で読み取り中の短い共有違反が起きても、プロセスの出力の回収を中断しない
    for (let attempt = 0; ; ++attempt)
    {
        try
        {
            renameSync(temporary, join(directory, "status.json"));
            return;
        }
        catch (failure)
        {
            if (process.platform !== "win32" || !["EPERM", "EBUSY", "EACCES"].includes(failure.code) || attempt >= 6)
            {
                throw failure;
            }
            Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 5 * 2 ** attempt);
        }
    }
}

export function observe_line(state, line)
{
    line = line.trim();
    if (!line)
    {
        return;
    }
    state.lastLine = line.slice(0, 512);
    if (state.kind === "build")
    {
        if (/Build files have been written|MSBuild (version|バージョン)|\.vcxproj ->/i.test(line))
        {
            state.phase = "build";
        }
        if (/\.vcxproj ->/i.test(line))
        {
            ++state.targetsReported;
        }
    }
    else
    {
        const count = /^(\d+)\/\d+ Test\s+#/.exec(line);
        if (count)
        {
            state.testsReported = Number(count[1]);
        }
    }
    // 無関係なログを失敗原因にせず、成否は必ず終了コードと実行ごとの試験結果から決める
    if (/(\b(fatal error|error|warning)\b|CMake Error|エラー|警告|\*+Failed|\*+Timeout)/i.test(line))
    {
        state.diagnostics.push(line.slice(0, 600));
        if (state.diagnostics.length > 12)
        {
            state.diagnostics.shift();
            ++state.omittedDiagnostics;
        }
    }
}

function run_command(command, cwd, directory, state)
{
    return new Promise((resolve, reject) =>
    {
        let error;
        let lastUpdate = 0;
        const fd = openSync(join(directory, "run.log"), "a");
        let child;
        try
        {
            child = spawn(command[0], command[1], { cwd, shell: false, windowsHide: true,
                stdio: ["ignore", "pipe", "pipe"] });
        }
        catch (failure)
        {
            closeSync(fd);
            throw failure;
        }
        for (const stream of [child.stdout, child.stderr])
        {
            let pending = "";
            stream.setEncoding("utf8");
            stream.on("data", chunk =>
            {
                if (error)
                {
                    return;
                }
                try
                {
                    writeSync(fd, chunk);
                    const lines = (pending + chunk).split(/\r?\n/);
                    pending = lines.pop().slice(0, 4096);
                    for (const line of lines)
                    {
                        observe_line(state, line);
                    }
                    if (Date.now() - lastUpdate > 1000)
                    {
                        publish(directory, state);
                        lastUpdate = Date.now();
                    }
                }
                catch (failure)
                {
                    error = failure;
                }
            });
            stream.on("end", () => observe_line(state, pending));
            stream.on("error", reason => { error = reason; });
        }
        child.on("error", reason => { error = reason; });
        // 終了直後に残る標準出力も受け取ってから確定する
        child.once("close", (code, signal) =>
        {
            closeSync(fd);
            if (error)
            {
                reject(error);
            }
            else
            {
                resolve({ exitCode: code, signal });
            }
        });
    });
}

// 同じビルド木を使うクライアント同士で Configure と CTest の実行を重ねない
export class Runs
{
    constructor(gameProject, repo = root)
    {
        this.project = gameProject;
        this.repo = repo;
        this.base = join(repo, "out", "CueEngineMCP");
        this.lock = join(this.base, "active");
    }

    active()
    {
        try
        {
            return readFileSync(this.lock, "utf8");
        }
        catch (error)
        {
            if (error.code !== "ENOENT")
            {
                throw error;
            }
            return null;
        }
    }

    acquire(id)
    {
        mkdirSync(this.base, { recursive: true });
        try
        {
            writeFileSync(this.lock, id, { flag: "wx" });
        }
        catch (error)
        {
            if (error.code === "EEXIST")
            {
                throw new Error("busy: ほかの処理が実行中です " + (this.active() || ""));
            }
            throw error;
        }
    }

    project_status(configuration)
    {
        return { ...engine_inputs(configuration, this.project, this.repo), activeRunId: this.active() };
    }

    async list(configuration)
    {
        this.acquire("list_tests");
        try
        {
            return await registered_tests(engine_inputs(configuration, this.project, this.repo));
        }
        finally
        {
            unlinkSync(this.lock);
        }
    }

    async start(configuration, names)
    {
        const runId = randomUUID();
        this.acquire(runId);
        try
        {
            const inputs = engine_inputs(configuration, this.project, this.repo);
            const directory = join(this.base, runId);
            if (names)
            {
                check_selection(names, await registered_tests(inputs));
            }
            else
            {
                build_command(inputs);
            }
            mkdirSync(directory);
            if (names)
            {
                writeFileSync(join(directory, "selection.txt"), names.join("\n") + "\n");
            }
            const state = { runId, configuration, project: inputs.project?.file ?? null, pid: process.pid,
                kind: names ? "tests" : "build", phase: "starting", status: "running",
                startedAt: new Date().toISOString(), exitCode: null, diagnostics: [], omittedDiagnostics: 0,
                ...(names ? { testsReported: 0, testsRequested: names.length } : { targetsReported: 0 }) };
            writeFileSync(join(directory, "run.log"), "");
            publish(directory, state);
            // クライアントの切断で stdio サーバーが終了しても実行・集計・排他解除は独立して続ける
            const worker = spawn(process.execPath, [join(import.meta.dirname, "Worker.mjs"), runId,
                configuration, state.kind, state.project || ""], {
                cwd: this.repo, windowsHide: true, detached: true, stdio: "ignore"
            });
            await once(worker, "spawn");
            worker.unref();
            return { runId, configuration, kind: state.kind, status: state.status };
        }
        catch (error)
        {
            unlinkSync(this.lock);
            throw error;
        }
    }

    async execute(runId, configuration, kind)
    {
        const directory = directory_for(this.base, runId);
        const state = JSON.parse(readFileSync(join(directory, "status.json"), "utf8"));
        if (this.active() !== runId || state.phase !== "starting" || state.configuration !== configuration ||
            state.kind !== kind || state.project !== (this.project || null))
        {
            throw new Error("実行対象が一致しません");
        }
        try
        {
            state.pid = process.pid;
            state.phase = kind === "tests" ? "ctest" : "configure";
            publish(directory, state);
            const inputs = engine_inputs(configuration, this.project, this.repo);
            const names = kind === "tests" ?
                readFileSync(join(directory, "selection.txt"), "utf8").trimEnd().split("\n") : null;
            const command = names ? test_command(inputs, directory) : build_command(inputs);
            Object.assign(state, await run_command(command, this.repo, directory, state));
            if (names)
            {
                state.results = await test_results(directory, names);
            }
            const passed = !names || (state.results.complete && state.results.passed === names.length);
            state.status = state.exitCode === 0 && passed ? "succeeded" : "failed";
        }
        catch (error)
        {
            state.status = "failed";
            state.error = error.message.slice(0, 1024);
        }
        finally
        {
            state.finishedAt = new Date().toISOString();
            state.phase = "finished";
            try
            {
                publish(directory, state);
            }
            finally
            {
                unlinkSync(this.lock);
            }
        }
    }

    status(id)
    {
        const directory = directory_for(this.base, id);
        const state = JSON.parse(readFileSync(join(directory, "status.json"), "utf8"));
        if (state.status === "running")
        {
            try
            {
                process.kill(state.pid, 0);
            }
            catch (error)
            {
                if (error.code === "ESRCH")
                {
                    state.status = "interrupted";
                }
            }
        }
        state.elapsedMs = (state.finishedAt ? Date.parse(state.finishedAt) : Date.now()) - Date.parse(state.startedAt);
        return state;
    }

    // 既定は末尾。offset を使うと前回の続きから UTF-8 文字を分断せずに追える
    read_log(id, offset, limit)
    {
        const fd = openSync(join(directory_for(this.base, id), "run.log"), "r");
        try
        {
            const size = fstatSync(fd).size;
            const from = offset ?? Math.max(0, size - limit);
            if (from > size)
            {
                throw new Error("invalid_offset: ログの終端を超えています");
            }
            const data = Buffer.alloc(Math.min(size - from, limit + 1));
            const count = readSync(fd, data, 0, data.length, from);
            let end = Math.min(count, limit);
            while (end > 0 && end < count && (data[end] & 0xc0) === 0x80)
            {
                --end;
            }
            let first = 0;
            while (first < end && (data[first] & 0xc0) === 0x80)
            {
                ++first;
            }
            return { runId: id, offset: from + first, nextOffset: from + end, size,
                text: data.toString("utf8", first, end) };
        }
        finally
        {
            closeSync(fd);
        }
    }
}
