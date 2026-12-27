import assert from "node:assert/strict";
import { setTimeout as delay } from "node:timers/promises";

import { connect, invoke } from "./Client.mjs";

let client = await connect();

async function verify_run(name, args)
{
    const { runId } = await invoke(client, name, args);
    console.log(name, runId);
    if (process.argv.includes("--reconnect"))
    {
        // サーバーも一度停止し、別プロセスから同じ実行を追跡する
        await client.close();
        client = await connect();
        const other = await invoke(client, "project_status");
        if (other.activeRunId)
        {
            assert.equal(other.activeRunId, runId);
            if (name === "start_build")
            {
                await assert.rejects(invoke(client, "list_tests"), /busy/);
            }
        }
        console.log("Reconnected", runId);
    }
    const query = { runId };
    let state;
    let progress;
    do
    {
        await delay(2000);
        state = await invoke(client, "run_status", query);
        const marker = [state.status, state.phase, Math.floor((state.targetsReported ?? 0) / 20) * 20,
            state.testsReported].join(" ");
        if (progress !== marker)
        {
            console.log(marker, state.lastLine?.slice(0, 94));
            progress = marker;
        }
    } while (state.status === "running" && state.elapsedMs < 1800000);
    const tail = await invoke(client, "read_log", query);
    console.log(state.status, state.exitCode, state.elapsedMs, state.results, tail.size);
    if (state.status !== "succeeded")
    {
        console.error(state.error, state.diagnostics, tail.text.slice(-1000));
    }
    assert.equal(state.status, "succeeded");
    assert.equal(state.exitCode, 0);
    assert.ok(tail.size > 0);
    assert.equal(tail.nextOffset, tail.size);
    if (args.names)
    {
        assert.equal(state.results.passed, args.names.length);
    }
}

try
{
    const info = await invoke(client, "project_status");
    console.log(info.version, info.sample.startupScene);
    if (!process.argv.includes("--skip-build"))
    {
        await verify_run("start_build", {});
    }
    const listing = await invoke(client, "list_tests", { filter: "RotateCube" });
    console.log("CTest", listing.total, listing.names);
    assert.ok(listing.names.includes("Cue.RotateCube.CueRuntimeAuthoring"));
    await verify_run("start_tests", { names: ["Cue.Runtime.SaveSlots", "Cue.Editor.Document",
        "Cue.Editor.Application", "Cue.Editor.Ui"] });
    if (process.argv.includes("--authoring"))
    {
        await verify_run("start_tests", { names: ["Cue.RotateCube.CueRuntimeAuthoring"] });
    }
}
finally
{
    await client.close();
}
