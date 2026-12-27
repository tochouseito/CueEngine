import { Runs } from "./Runs.mjs";

// 標準入出力と MCP 接続を持たず、指定された1件の処理だけを担当する
const [runId, configuration, kind, project] = process.argv.slice(2);
await new Runs(project || undefined, process.cwd()).execute(runId, configuration, kind);
