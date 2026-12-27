import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
import { join } from "node:path";

export async function connect()
{
    const client = new Client({ name: "cue-engine-validation", version: "0.1.0" });
    const transport = new StdioClientTransport({
        command: process.execPath, args: [join(import.meta.dirname, "../Server.mjs")],
        env: process.env, stderr: "inherit"
    });
    await client.connect(transport);
    return client;
}

export async function invoke(client, name, args = {})
{
    const reply = await client.callTool({ name, arguments: args });
    if (reply.isError)
    {
        throw new Error(reply.content[0].text);
    }
    return reply.structuredContent;
}
