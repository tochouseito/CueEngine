import { randomUUID } from "node:crypto";
import { createConnection } from "node:net";
import { z } from "zod";

const prefix = "CUE_EDITOR_MCP/1 STATUS ";
const maxReplyBytes = 512;
const actionPrefix = "CUE_EDITOR_MCP/2 ";
const playStates = new Set(["Idle", "Describing", "Starting", "Running", "Stopping", "Stopped",
    "Failed", "WaitingForDebugger"]);

// Foundation/Uuid.h と同じ小文字の非ゼロ UUID だけを受理し、任意のパスを渡せないようにする
export function pipe_name(session)
{
    if (typeof session !== "string" || !/^[\da-f]{8}-(?:[\da-f]{4}-){3}[\da-f]{12}$/.test(session) ||
        session === "00000000-0000-0000-0000-000000000000")
    {
        throw new Error("--session requires a non-zero lowercase UUID");
    }
    return "\\\\.\\pipe\\CueEditor.MCP." + session;
}

function parse_reply(data, request, session)
{
    // 改行を含む複数応答・異なる要求や接続先・未知の状態を採用しない
    const expected = request + " " + session + " ";
    if (!data.startsWith(expected) || !data.endsWith("\n"))
    {
        return { status: "protocol_error" };
    }
    const fields = data.slice(expected.length, -1).split(" ");
    const [pid, project, scene, playState] = fields;
    if (fields.length !== 4 || !/^[1-9]\d{0,9}$/.test(pid) || Number(pid) > 0xffffffff ||
        !/^[01]$/.test(project) || !/^[01]$/.test(scene) || !playStates.has(playState))
    {
        return { status: "protocol_error" };
    }
    return { status: "connected", protocolVersion: 1, pid: Number(pid),
        hasProject: project === "1", hasScene: scene === "1", playState };
}

const sceneSchema = z.strictObject({
    source: z.literal("authoring"), projectId: z.string(), projectName: z.string(),
    sceneId: z.string(), sceneName: z.string(), file: z.string().nullable(), objectCount: z.int().nonnegative(),
    selection: z.string().nullable(), secondaryCount: z.int().nonnegative(), dirty: z.boolean(), canUndo: z.boolean(),
    canRedo: z.boolean(), draft: z.boolean(), revision: z.int().nonnegative(), playState: z.enum([...playStates]),
    canControl: z.boolean(), canEdit: z.boolean(), generation: z.uuid()
});
const objectSchema = z.strictObject({
    objectId: z.string(), name: z.string(), active: z.boolean(), parentId: z.string().nullable(),
    sourcePrefabId: z.string().nullable()
});
const sceneReply = z.strictObject({ scene: sceneSchema });
const replySchemas = {
    SCENE: sceneReply,
    LIST: sceneReply.extend({ objects: z.array(objectSchema).max(16), nextOffset: z.int().nonnegative().nullable() }),
    INSPECT: sceneReply.extend({ object: objectSchema, fields: z.string() })
};
const controlReply = sceneReply.extend({ action: z.string(), target: z.string(), before: sceneSchema });

function parse_action(data, request, session, command)
{
    const expected = request + " " + session + " ";
    const invalid = { status: "protocol_error" };
    if (!data.startsWith(expected) || data.indexOf("\n") !== data.length - 1)
    {
        return invalid;
    }
    try
    {
        const result = JSON.parse(data.slice(expected.length));
        if (typeof result?.error === "string")
        {
            return { status: "rejected", error: result.error };
        }
        const reply = (replySchemas[command.action] ?? controlReply).parse(result);
        const previous = reply.before ?? reply.scene;
        if (command.action !== "SCENE" && (previous.generation !== command.generation ||
            previous.sceneId !== command.sceneId || reply.scene.sceneId !== command.sceneId))
        {
            return invalid;
        }
        if (reply.before && (reply.action !== command.action || reply.target !== command.target))
        {
            return invalid;
        }
        if (reply.object)
        {
            if (reply.object.objectId !== command.target)
            {
                return invalid;
            }
            // 値中の等号を保存し、保存形式の数値や参照を勝手に変換しない
            reply.fields = Object.fromEntries(reply.fields.split("\n").filter(Boolean).map(line =>
            {
                const index = line.indexOf("=");
                if (index <= 0)
                {
                    throw new Error("Invalid field");
                }
                return [line.slice(0, index), line.slice(index + 1)];
            }));
        }
        return { status: "connected", protocolVersion: 2, ...reply };
    }
    catch
    {
        return invalid;
    }
}

// 接続待ち・再試行・分割受信を一つの期限に収める。応答待ち中に切れた要求は再送しない
function exchange(path, session, timeoutMs, wasConnected, command)
{
    const request = (command ? actionPrefix : prefix) + randomUUID();
    const deadline = Date.now() + timeoutMs;
    const line = command ? [request, deadline, command.action, command.generation, command.sceneId, command.target,
        command.name].filter(item => item !== undefined).join(" ") : request;
    const limit = command ? 65536 : maxReplyBytes;
    return new Promise(resolve =>
    {
        let socket;
        let retry;
        let finished = false;
        let connected = false;
        let data = Buffer.alloc(0);
        const timer = setTimeout(() => finish({ status: "timeout" }), timeoutMs);

        function finish(result)
        {
            if (finished)
            {
                return;
            }
            finished = true;
            clearTimeout(timer);
            clearTimeout(retry);
            socket?.destroy();
            // 書き込み開始後の通信断では成功・失敗を断定しない
            const unknown = connected && command && !Object.hasOwn(replySchemas, command.action) &&
                !["connected", "rejected"].includes(result.status);
            resolve({ session, ...result, ...(unknown ? { outcome: "unknown" } : {}) });
        }

        function attempt()
        {
            const peer = createConnection(path);
            socket = peer;
            peer.once("connect", () =>
            {
                if (finished || Date.now() >= deadline)
                {
                    finish({ status: "timeout" });
                    return;
                }
                connected = true;
                peer.write(line + "\n");
            });
            peer.on("data", chunk =>
            {
                if (data.length + chunk.length > limit)
                {
                    finish({ status: "protocol_error" });
                    return;
                }
                data = Buffer.concat([data, chunk]);
                if (data.includes(10))
                {
                    finish(command ? parse_action(data.toString("utf8"), request, session, command)
                        : parse_reply(data.toString("utf8"), request, session));
                }
            });
            peer.once("error", error =>
            {
                if (finished)
                {
                    return;
                }
                // 前のクライアントの切断から Editor が次の受付に戻るまでだけ再試行する
                if (!connected && error.code === "EBUSY")
                {
                    socket = undefined;
                    retry = setTimeout(attempt, 20);
                    return;
                }
                if (connected || error.code === "ENOENT")
                {
                    finish({ status: connected || wasConnected ? "disconnected" : "not_running" });
                    return;
                }
                finish({ status: "unavailable", code: error.code ?? "UNKNOWN" });
            });
            peer.once("close", () =>
            {
                if (socket === peer)
                {
                    finish({ status: "disconnected" });
                }
            });
        }
        attempt();
    });
}

export function create_editor(session, timeoutMs = 2000)
{
    if (process.platform !== "win32")
    {
        throw new Error("CueEditor requires Windows");
    }
    const path = pipe_name(session);
    if (!Number.isSafeInteger(timeoutMs) || timeoutMs < 50 || timeoutMs > 30000)
    {
        throw new Error("--timeout-ms must be an integer between 50 and 30000");
    }
    let wasConnected = false;
    async function send(command)
    {
        const result = await exchange(path, session, timeoutMs, wasConnected, command);
        if (result.status === "connected")
        {
            wasConnected = true;
        }
        return result;
    }
    return {
        status: () => send(),
        action(action, { generation = "-", sceneId = "-", objectId, offset, name } = {})
        {
            const target = objectId ?? offset?.toString() ?? "-";
            return send({ action, generation, sceneId, target, name });
        }
    };
}
