import { parseArgs } from "node:util";
import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { z } from "zod";

import { configurations } from "./Engine.mjs";
import { Runs } from "./Runs.mjs";

const { values } = parseArgs({ options: { project: { type: "string" } } });
const runs = new Runs(values.project);
const server = new McpServer({ name: "cue-engine", version: "0.1.0" });
const configuration = z.enum(configurations).default("Debug");
const runId = z.uuid();

// stdout は MCP 通信専用。ビルドログと診断は実行 ID を通して取得する
function register(name, description, input, readOnly, action)
{
    server.registerTool(name, {
        description,
        inputSchema: z.strictObject(input),
        annotations: { readOnlyHint: readOnly, destructiveHint: !readOnly, idempotentHint: readOnly, openWorldHint: false }
    }, async args =>
    {
        try
        {
            const result = await action(args);
            return { structuredContent: result, content: [{ type: "text", text: JSON.stringify(result) }] };
        }
        catch (error)
        {
            return { isError: true, content: [{ type: "text", text: error.message.slice(0, 1200) }] };
        }
    });
}

register("project_status", "Engine・対象 Project・サンプル・CMake キャッシュと生成物を照会する。構成生成はしない。",
    { configuration }, true, args => runs.project_status(args.configuration));
register("list_tests", "登録済み CTest の名前を取得する。filter は部分一致。", {
    configuration, filter: z.string().max(200).default(""), offset: z.int().nonnegative().default(0),
    limit: z.int().min(1).max(200).default(100)
}, true, async args =>
{
    const all = await runs.list(args.configuration);
    const names = all.filter(name => name.toLowerCase().includes(args.filter.toLowerCase()));
    return { configuration: args.configuration, total: all.length, matched: names.length,
        names: names.slice(args.offset, args.offset + args.limit) };
});
register("start_build", "明示された構成で標準ビルドを開始する。実行 ID で経過を確認できる。",
    { configuration }, false, args => runs.start(args.configuration));
register("start_tests", "登録名を完全一致で指定して CTest を開始する。統合試験はアプリを起動する場合がある。",
    { configuration, names: z.array(z.string().min(1).max(256)).min(1).max(64) },
    false, args => runs.start(args.configuration, args.names));
register("run_status", "実行段階、進捗、終了コード、診断、各テストの結果を確認する。",
    { runId }, true, args => runs.status(args.runId));
register("read_log", "指定した実行のログをバイト単位で取得する。既定は末尾。続きは nextOffset を渡す。",
    { runId, offset: z.int().nonnegative().optional(), limit: z.int().min(256).max(32768).default(4096) },
    true, args => runs.read_log(args.runId, args.offset, args.limit));

await server.connect(new StdioServerTransport());
