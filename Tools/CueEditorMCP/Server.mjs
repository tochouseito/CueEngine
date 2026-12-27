import { parseArgs } from "node:util";
import { execFile } from "node:child_process";
import { join } from "node:path";
import { promisify } from "node:util";
import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { z } from "zod";

import { create_editor } from "./Editor.mjs";

const { values } = parseArgs({ options: {
    session: { type: "string" }, "timeout-ms": { type: "string" },
    "allow-control": { type: "boolean" }, "allow-capture": { type: "boolean" }
} });
const editor = create_editor(values.session, Number(values["timeout-ms"] ?? 2000));
const server = new McpServer({ name: "cue-editor", version: "0.1.0" });

// 接続先は起動時に固定し、照会の引数から別の Editor に切り替えられないようにする
server.registerTool("editor_status", {
    description: "指定された CueEditor の接続、Project と Scene の有無、Play 状態を照会する。起動・編集は行わない。",
    inputSchema: z.strictObject({}),
    annotations: { readOnlyHint: true, destructiveHint: false, idempotentHint: true, openWorldHint: false }
}, async () =>
{
    const result = await editor.status();
    return { structuredContent: result, content: [{ type: "text", text: JSON.stringify(result) }] };
});

const id = z.string().regex(/^[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}$/);
const context = { sceneId: id, generation: id };
const target = { ...context, objectId: id };

function result(data)
{
    return { isError: data.status !== "connected", structuredContent: data,
        content: [{ type: "text", text: JSON.stringify(data) }] };
}

function register(name, description, input, action, readOnly = true)
{
    server.registerTool(name, {
        description, inputSchema: z.strictObject(input),
        annotations: { readOnlyHint: readOnly, destructiveHint: !readOnly, idempotentHint: readOnly, openWorldHint: false }
    }, async args => result(await editor.action(action, args)));
}

register("get_scene", "編集正本の Scene、選択、Dirty、Undo／Redo、Play 状態と照合用 generation を取得する。",
    {}, "SCENE");
register("list_objects", "指定した世代の Hierarchy を 16 件ずつ取得する。親子を永続 ID で表す。",
    { ...context, offset: z.int().nonnegative().default(0) }, "LIST");
register("get_inspector", "編集正本の指定 Object の Inspector 保存値を取得する。選択は変えない。",
    target, "INSPECT");

// 編集の権限は起動時だけ設定する。照会専用の接続には操作ツール自体を公開しない
if (values["allow-control"])
{
    register("select_object", "指定した Object だけを選択する。", target, "SELECT", false);
    register("rename_object", "指定した Object を改名する。保存は行わない。", {
        ...target, name: z.string().min(1).max(256).refine(value => !/[\x00-\x1f]/.test(value))
    }, "RENAME", false);
    register("save_scene", "指定 Scene を現在のファイルに保存する。別名保存や上書き確認は行わない。",
        context, "SAVE", false);
    register("start_play", "現在の編集内容で別プロセス Play を開始する。自動ビルドはしない。",
        context, "PLAY", false);
    register("stop_play", "Editor が所有する Play の停止を要求する。終了は editor_status で確認する。",
        context, "STOP", false);
}

if (values["allow-capture"])
{
    server.registerTool("capture_editor", {
        description: "指定世代の CueEditor のクライアント領域だけを PNG で返す。ファイル保存は行わない。",
        inputSchema: z.strictObject(context),
        annotations: { readOnlyHint: true, destructiveHint: false, idempotentHint: false, openWorldHint: false }
    }, async args =>
    {
        const current = await editor.status();
        if (current.status !== "connected")
        {
            return result(current);
        }
        const rejected = error => result({ status: "rejected", session: current.session, error });
        const matches = reply => reply.scene?.generation === args.generation && reply.scene.sceneId === args.sceneId;
        if (!matches(await editor.action("SCENE")))
        {
            return rejected("stale_target");
        }
        try
        {
            // Editor の PID・Session と Window クラスを照合し、デスクトップにはフォールバックしない
            const { stdout } = await promisify(execFile)("pwsh", ["-NoProfile", "-NonInteractive", "-File",
                join(import.meta.dirname, "CaptureEditor.ps1"), "-EditorProcessId", String(current.pid),
                "-Session", current.session], { windowsHide: true, timeout: 10000, maxBuffer: 16 * 1024 * 1024 });
            if (!matches(await editor.action("SCENE")))
            {
                return rejected("stale_target");
            }
            return { content: [{ type: "image", mimeType: "image/png", data: stdout.trim() }] };
        }
        catch
        {
            return rejected("capture_unavailable");
        }
    });
}

await server.connect(new StdioServerTransport());
