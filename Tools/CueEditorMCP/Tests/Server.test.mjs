import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { once } from "node:events";
import { createServer } from "node:net";
import test from "node:test";

import { create_editor, pipe_name } from "../Editor.mjs";
import { connect, status } from "./Client.mjs";

// 固有の Pipe で応答の途中切断や遅延を再現し、利用中の Editor には接続しない
async function mock(t, respond, version = 1)
{
    const session = randomUUID();
    const server = createServer(socket =>
    {
        let data = "";
        socket.on("error", () => {});
        socket.on("data", chunk =>
        {
            data += chunk;
            if (data.endsWith("\n"))
            {
                if (version === 1)
                {
                    assert.match(data, /^CUE_EDITOR_MCP\/1 STATUS [0-9a-f-]{36}\n$/);
                }
                else
                {
                    assert.match(data, /^CUE_EDITOR_MCP\/2 [0-9a-f-]{36} \d+ [A-Z]+ [^\n]+\n$/);
                }
                respond(socket, data.slice(0, -1), session);
            }
        });
    });
    server.listen(pipe_name(session));
    await once(server, "listening");
    t.after(() => server.close());
    return session;
}

test("接続先は小文字の非ゼロ UUID で固定し、待ち時間を制限する", () =>
{
    for (const id of ["", undefined, "../other", randomUUID() + "\n", "00000000-0000-0000-0000-000000000000"])
    {
        assert.throws(() => create_editor(id), /UUID/);
    }
    for (const timeout of [0, 30.5, NaN, 30001])
    {
        assert.throws(() => create_editor(randomUUID(), timeout), /timeout/);
    }
});

test("stdio の既定は照会専用で未起動を判別する", async t =>
{
    const session = randomUUID();
    const client = await connect(session);
    t.after(() => client.close());
    const { tools } = await client.listTools();
    assert.deepEqual(tools.map(tool => tool.name), ["editor_status", "get_scene", "list_objects", "get_inspector"]);
    assert.ok(tools.every(tool => tool.annotations.readOnlyHint));
    assert.deepEqual(await status(client), { session, status: "not_running" });
    const result = await client.callTool({ name: "editor_status", arguments: { session: randomUUID() } });
    assert.equal(result.isError, true);
});

test("応答が分割されても組み立て、接続先と Play 状態を返す", async t =>
{
    const id = await mock(t, (socket, request, session) =>
    {
        socket.write(request);
        setTimeout(() => socket.end(" " + session + " 123 1 1 Running\n"), 15);
    });
    const editor = create_editor(id);
    assert.deepEqual(await editor.status(), { session: id, status: "connected",
        protocolVersion: 1, pid: 123, hasProject: true, hasScene: true, playState: "Running" });
});

test("途中切断と期限切れは区別し、次の照会で復帰する", async t =>
{
    let count = 0;
    const id = await mock(t, (socket, request, session) =>
    {
        ++count;
        if (count === 1)
        {
            socket.end("CUE_EDITOR");
        }
        if (count === 3)
        {
            socket.end(request + " " + session + " 123 0 0 Idle\n");
        }
    });
    const client = await connect(id, 300);
    t.after(() => client.close());
    assert.equal((await status(client)).status, "disconnected");
    assert.equal((await status(client)).status, "timeout");
    assert.equal((await status(client)).status, "connected");
    assert.equal(count, 3);
});

test("別の要求、Session、バージョン、破損データや過大な応答を拒否する", async t =>
{
    const replies = [
        (request, session) => request.replace(/ [^ ]+$/, " " + randomUUID()) + " " + session + " 1 1 1 Idle\n",
        request => request + " " + randomUUID() + " 1 1 1 Idle\n",
        (request, session) => request.replace("/1", "/2") + " " + session + " 1 1 1 Idle\n",
        (request, session) => request + " " + session + " 0 2 1 Idle\n",
        (request, session) => request + " " + session + " 1 1 1 Idle\nextra\n",
        () => "x".repeat(513)
    ];
    let index = 0;
    const id = await mock(t, (socket, request, session) => socket.end(replies[index++](request, session)));
    const editor = create_editor(id);
    for (const _ of replies)
    {
        assert.equal((await editor.status()).status, "protocol_error");
    }
});

test("操作と撮影の明示許可を分け、保存先の指定や改行の混入を拒否する", async t =>
{
    const client = await connect(randomUUID(), 1000, ["--allow-control"]);
    t.after(() => client.close());
    const { tools } = await client.listTools();
    assert.equal(tools.some(tool => tool.name === "capture_editor"), false);
    assert.deepEqual(tools.filter(tool => !tool.annotations.readOnlyHint).map(tool => tool.name),
        ["select_object", "rename_object", "save_scene", "start_play", "stop_play"]);
    const context = { generation: randomUUID(), sceneId: randomUUID() };
    for (const [name, args] of [["save_scene", { ...context, path: "other.cuescene" }],
        ["select_object", { objectId: randomUUID() }],
        ["rename_object", { ...context, name: "bad\nPLAY", objectId: randomUUID() }]])
    {
        const reply = await client.callTool({ name, arguments: args });
        assert.equal(reply.isError, true);
        assert.equal(reply.structuredContent, undefined);
    }
});

test("別の世代の Inspector 応答を拒否し、値に等号を含む UTF-8 フィールドを復元する", async t =>
{
    const context = { generation: randomUUID(), sceneId: randomUUID(), objectId: randomUUID() };
    let count = 0;
    const session = await mock(t, (socket, line, session) =>
    {
        const [prefix, nonce, , command, generation, sceneId, objectId] = line.split(" ");
        assert.equal(command, "INSPECT");
        assert.deepEqual({ sceneId, generation, objectId }, context);
        const scene = {
            source: "authoring", projectId: randomUUID(), projectName: "Test", sceneId, sceneName: "Sample",
            file: "Sample.cuescene", objectCount: 1, selection: null, secondaryCount: 0, dirty: false,
            canUndo: false, canRedo: false, draft: false, revision: 1, playState: "Idle",
            canControl: false, canEdit: false, generation: count++ === 0 ? randomUUID() : generation
        };
        const object = { objectId, name: "Cube", active: true, parentId: null, sourcePrefabId: null };
        socket.end([prefix, nonce, session, JSON.stringify({ scene, object, fields: "label=テスト=1\n" })].join(" ") + "\n");
    }, 2);
    const editor = create_editor(session);
    assert.equal((await editor.action("INSPECT", context)).status, "protocol_error");
    assert.deepEqual((await editor.action("INSPECT", context)).fields, { label: "テスト=1" });
});

test("操作開始後の通信断は結果不明として報告し、操作を再送しない", async t =>
{
    let received = 0;
    const session = await mock(t, socket =>
    {
        received++;
        socket.end();
    }, 2);
    const reply = await create_editor(session).action("SAVE", { generation: randomUUID(), sceneId: randomUUID() });
    assert.equal(reply.status, "disconnected");
    assert.equal(reply.outcome, "unknown");
    assert.equal(received, 1);
});
