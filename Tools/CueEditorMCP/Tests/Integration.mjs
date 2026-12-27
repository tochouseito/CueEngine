import assert from "node:assert/strict";
import { spawn, execFileSync } from "node:child_process";
import { randomUUID } from "node:crypto";
import { once } from "node:events";
import { cpSync, mkdtempSync, readFileSync, realpathSync, rmSync } from "node:fs";
import { createConnection } from "node:net";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { setTimeout as delay } from "node:timers/promises";

import { create_editor, pipe_name } from "../Editor.mjs";
import { connect, status } from "./Client.mjs";

const root = resolve(import.meta.dirname, "../../..");
const exe = join(root, "out/build/windows-vs2026/bin/Debug/CueEditorHost.exe");
const sample = join(root, "Samples/RotateCube");
const showCapture = process.argv.includes("--visible-capture");
const build = resolve(process.argv.slice(2).find(value => value !== "--visible-capture") ??
    join(sample, "Build/Windows/x64/Development"));
const session = randomUUID();
const parent = realpathSync(tmpdir());
const folder = mkdtempSync(join(parent, "CueEditorMcp-"));
const project = join(folder, "RotateCube.cueproj");
const scene = join(folder, "Content/Scenes/RotateCube.cuescene");

async function wait_for_editor(client, process)
{
    const deadline = Date.now() + 90000;
    while (Date.now() < deadline)
    {
        assert.equal(process.exitCode, null, "Editor exited before initialization");
        const reply = await status(client);
        if (reply.status === "connected")
        {
            return reply;
        }
        assert.ok(["not_running", "disconnected", "timeout"].includes(reply.status), JSON.stringify(reply));
        await delay(150);
    }
    throw new Error("Editor startup timed out");
}

async function close_test_editor(child)
{
    if (child.exitCode !== null)
    {
        return;
    }
    try
    {
        // この試験が起動した PID だけを対象にし、通常のウィンドウ終了を通す
        execFileSync("pwsh", ["-NoProfile", "-NonInteractive", "-File",
            join(import.meta.dirname, "CloseTestEditor.ps1"), "-EditorProcessId", String(child.pid), "-Session", session],
            { windowsHide: true, timeout: 10000 });
        await once(child, "exit", { signal: AbortSignal.timeout(60000) });
        assert.equal(child.exitCode, 0);
    }
    finally
    {
        if (child.exitCode === null)
        {
            child.kill();
            await once(child, "exit", { signal: AbortSignal.timeout(5000) });
        }
    }
}

async function check_bad_request(payload, whileConnected)
{
    // 不完全な要求や未実装の操作を送った接続は、応答を受けずに閉じられる
    await delay(150);
    const socket = createConnection(pipe_name(session));
    let data = "";
    socket.on("data", chunk => { data += chunk; });
    try
    {
        await once(socket, "connect", { signal: AbortSignal.timeout(4000) });
        socket.write(payload);
        const closed = once(socket, "close", { signal: AbortSignal.timeout(6000) }).catch(error =>
        {
            // Windows の DisconnectNamedPipe は受信待ちの相手に EPIPE を返すことがある
            assert.equal(error.code, "EPIPE");
            assert.equal(error.syscall, "read");
        });
        await Promise.all([closed, whileConnected?.()]);
        assert.equal(data, "");
    }
    finally
    {
        socket.destroy();
    }
}

async function check_instance(client, withProject)
{
    const args = ["--mcp-session", session];
    if (withProject)
    {
        args.push("--project", project);
    }
    const child = spawn(exe, args, { cwd: folder, windowsHide: true, stdio: "ignore" });
    await once(child, "spawn");
    try
    {
        const expected = { session, status: "connected", protocolVersion: 1, pid: child.pid,
            hasProject: withProject, hasScene: withProject, playState: "Idle" };
        const first = await wait_for_editor(client, child);
        console.log(first);
        assert.deepEqual(first, expected);
        // 別の Session の Editor を自動発見・選択しない
        assert.equal((await create_editor(randomUUID()).status()).status, "not_running");
        for (let i = 0; i < 10; ++i)
        {
            assert.deepEqual(await status(client), expected);
        }
        if (withProject)
        {
            await check_bad_request("CUE_EDITOR_MCP/1 SAVE " + randomUUID() + "\n");
            await check_bad_request("x".repeat(2049));
            // 受信途中で止まった相手が枠を占有しても、照会は自身の期限で終了する
            await check_bad_request("CUE_EDITOR_MCP/1 STATUS ", async () =>
            {
                const reply = await status(client);
                assert.equal(reply.status, "timeout");
            });
            assert.deepEqual(await status(client), expected);
        }
    }
    finally
    {
        await close_test_editor(child);
    }
    assert.equal((await status(client)).status, "disconnected");
}

async function call(client, name, args = {})
{
    const reply = await client.callTool({ name, arguments: args });
    assert.ok(!reply.isError, JSON.stringify(reply.content));
    return reply.structuredContent;
}

function context(state)
{
    return { sceneId: state.sceneId, generation: state.generation };
}

async function wait_for_state(client, predicate)
{
    const deadline = Date.now() + 120000;
    let state;
    while (Date.now() < deadline)
    {
        // 起動直後は Workspace 構成生成などで応答が遅いことがある。読取だけ期限内に再照会する
        const reply = await client.callTool({ name: "get_scene", arguments: {} });
        if (reply.structuredContent?.status === "timeout")
        {
            continue;
        }
        assert.ok(!reply.isError, JSON.stringify(reply.content));
        state = reply.structuredContent.scene;
        if (predicate(state))
        {
            return state;
        }
        if (state.playState === "Failed")
        {
            throw new Error("Play failed " + JSON.stringify(state));
        }
        await delay(150);
    }
    throw new Error("State timeout " + JSON.stringify(state));
}

async function check_expired(target)
{
    // 有効な世代・対象を持つ要求でも、期限後には編集を実行させない
    await delay(150);
    const socket = createConnection(pipe_name(session));
    try
    {
        await once(socket, "connect", { signal: AbortSignal.timeout(4000) });
        const nonce = randomUUID();
        socket.write(["CUE_EDITOR_MCP/2", nonce, Date.now() - 1000, "RENAME",
            target.generation, target.sceneId, target.objectId, "expired\n"].join(" "));
        let data = "";
        while (!data.includes("\n"))
        {
            const [part] = await once(socket, "data", { signal: AbortSignal.timeout(4000) });
            data += part;
        }
        assert.equal(data, "CUE_EDITOR_MCP/2 " + nonce + " " + session + " " + JSON.stringify({ error: "expired" }) + "\n");
    }
    finally
    {
        socket.destroy();
    }
}

async function check_rejected(client, name, args, error)
{
    const reply = await client.callTool({ name, arguments: args });
    assert.equal(reply.isError, true);
    assert.equal(reply.structuredContent?.error, error);
}

async function check_document(client, mode, oldTarget)
{
    const child = spawn(exe, [mode === "read" ? "--mcp-session" : "--mcp-control", session, "--project", project],
        { cwd: folder, windowsHide: mode !== "edit" || !showCapture, stdio: "ignore" });
    await once(child, "spawn");
    try
    {
        assert.equal((await wait_for_editor(client, child)).pid, child.pid);
        const initial = await wait_for_state(client, s => s.canEdit || (mode === "read" && !s.canControl));
        const objects = await call(client, "list_objects", context(initial));
        assert.equal(objects.objects.length, initial.objectCount);
        const objectId = objects.objects[0].objectId;
        const target = { ...context(initial), objectId };
        const inspect = await call(client, "get_inspector", target);
        assert.equal(inspect.object.name, mode === "reload" ? "検証用 Cube" : "Cube");
        assert.equal(inspect.fields["mesh.assetId"], "cue://engine/mesh/cube");
        assert.equal(inspect.fields["transform.position"], "0,0,0");
        assert.deepEqual((await call(client, "get_scene")).scene, initial);
        if (mode === "read")
        {
            await check_rejected(client, "rename_object", { ...target, name: "should fail" }, "read_only");
            console.log("PASS: read-only scene, hierarchy, inspector and independent control rejection");
            return;
        }
        if (mode === "reload")
        {
            await check_rejected(client, "select_object", oldTarget, "stale_target");
            console.log("PASS: persisted rename, restart and stale generation rejection");
            return;
        }
        await check_expired(target);
        assert.deepEqual((await call(client, "get_scene")).scene, initial);
        const selected = await call(client, "select_object", target);
        assert.equal(selected.scene.selection, objectId);
        assert.equal(selected.scene.dirty, false);
        await check_rejected(client, "rename_object", { ...target, name: "stale" }, "stale_target");
        const rename = await call(client, "rename_object",
            { ...context(selected.scene), objectId, name: "検証用 Cube" });
        assert.equal(rename.scene.dirty, true);
        assert.equal(rename.scene.canUndo, true);
        assert.equal(rename.before.selection, objectId);
        assert.equal(rename.before.dirty, false);
        const draft = await call(client, "get_inspector", { ...context(rename.scene), objectId });
        assert.equal(draft.object.name, "検証用 Cube");
        assert.deepEqual(draft.scene, rename.scene);
        assert.ok(!readFileSync(scene, "utf8").includes("検証用 Cube"));
        const saved = await call(client, "save_scene", context(draft.scene));
        assert.equal(saved.scene.dirty, false);
        assert.ok(readFileSync(scene, "utf8").includes("検証用 Cube"));
        console.log("PASS: explicit selection, rename, undo state, stale target and save");
        const playing = await call(client, "start_play", context(saved.scene));
        assert.ok(["Starting", "Running"].includes(playing.scene.playState));
        const running = await wait_for_state(client, state => state.playState === "Running");
        await check_rejected(client, "save_scene", context(running), "editor_busy");
        await call(client, "stop_play", context(running));
        const stopped = await wait_for_state(client, state => ["Stopped", "Idle"].includes(state.playState));
        assert.equal(stopped.dirty, false);
        const final = await call(client, "get_inspector", { ...context(stopped), objectId });
        assert.deepEqual(final.object, draft.object);
        assert.deepEqual(final.fields, draft.fields);
        console.log("PASS: Play, save blocked, stop, unchanged authoring values");
        if (showCapture)
        {
            const capture = await client.callTool({ name: "capture_editor", arguments: context(stopped) });
            assert.ok(!capture.isError, JSON.stringify(capture.structuredContent));
            assert.equal(capture.content[0].mimeType, "image/png");
            const bytes = Buffer.from(capture.content[0].data, "base64");
            assert.equal(bytes.subarray(0, 8).toString("hex"), "89504e470d0a1a0a");
            console.log("PASS: editor PNG", bytes.readUInt32BE(16), bytes.readUInt32BE(20));
        }
        else
        {
            console.log("SKIP: PNG requires --visible-capture");
        }
        return { ...context(stopped), objectId };
    }
    finally
    {
        await close_test_editor(child);
    }
}

let client;
try
{
    // サンプルの入力だけをコピーし、利用者の Project や生成済みのビルドを変更しない
    for (const entry of ["RotateCube.cueproj", "Content", "Source"])
    {
        cpSync(join(sample, entry), join(folder, entry), { recursive: true });
    }
    const beforeProject = readFileSync(project);
    const beforeScene = readFileSync(scene);
    client = await connect(session);
    assert.equal((await status(client)).status, "not_running");
    await check_instance(client, false);
    await check_instance(client, true);
    // 期限切れの検証後は、同時ビルド中の起動やシェーダー初回生成に余裕を持たせる
    await client.close();
    client = await connect(session, 15000, ["--allow-control", "--allow-capture"]);
    await check_document(client, "read");
    assert.deepEqual(readFileSync(project), beforeProject);
    assert.deepEqual(readFileSync(scene), beforeScene);
    console.log("PASS: launch, status, reconnect, malformed requests, idle expiry and unchanged project/scene");
    // 稼働中の開発 Project の Build 出力に書き込まない
    cpSync(build, join(folder, "Build/Windows/x64/Development"), { recursive: true });
    const previous = await check_document(client, "edit");
    await check_document(client, "reload", previous);
    assert.deepEqual(readFileSync(project), beforeProject);
}
finally
{
    await client?.close();
    if (realpathSync(folder) === folder && dirname(folder) === parent)
    {
        rmSync(folder, { recursive: true, force: true });
    }
}
