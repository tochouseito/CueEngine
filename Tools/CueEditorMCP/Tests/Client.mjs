import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { join } from "node:path";

export async function connect(session, timeoutMs = 2000, options = [])
{
    const client = new Client({ name: "cue-editor-validation", version: "0.1.0" });
    const transport = new StdioClientTransport({
        command: process.execPath,
        args: [join(import.meta.dirname, "../Server.mjs"), "--session", session, "--timeout-ms", String(timeoutMs), ...options],
        env: process.env, stderr: "inherit"
    });
    await client.connect(transport);
    return client;
}

export async function status(client)
{
    const result = await client.callTool({ name: "editor_status", arguments: {} });
    if (result.isError)
    {
        throw new Error(result.content[0].text);
    }
    return result.structuredContent;
}
