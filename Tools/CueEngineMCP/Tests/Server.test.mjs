import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { cpSync, existsSync, mkdirSync, mkdtempSync, realpathSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import test from "node:test";
import { setTimeout as delay } from "node:timers/promises";

import { build_command, check_selection, engine_inputs, root, test_results } from "../Engine.mjs";
import { Runs, observe_line } from "../Runs.mjs";
import { connect, invoke } from "./Client.mjs";

// 共有ビルド木を触らず、未構成・ゲーム切替・別プロセス実行を検査する
function fixture(t)
{
    const parent = realpathSync(tmpdir());
    const repo = mkdtempSync(join(parent, "CueMcpTest-"));
    t.after(() =>
    {
        if (realpathSync(repo) === repo && dirname(repo) === parent)
        {
            rmSync(repo, { recursive: true, force: true });
        }
    });
    for (const file of ["Engine/Version.json", "CMakePresets.json", "Samples/RotateCube/RotateCube.cueproj"])
    {
        cpSync(join(root, file), join(repo, file));
    }
    return repo;
}

test("stdio 接続は6操作に限定し、任意のコマンドやログパスを受け付けない", async t =>
{
    const client = await connect();
    t.after(() => client.close());
    const list = await client.listTools();
    assert.deepEqual(list.tools.map(tool => tool.name).sort(),
        ["list_tests", "project_status", "read_log", "run_status", "start_build", "start_tests"]);
    const info = await invoke(client, "project_status");
    assert.equal(info.configuration, "Debug");
    assert.equal(info.sample.name, "RotateCube");
    assert.ok(existsSync(info.sample.startupScene));
    for (const [name, args] of [
        ["start_build", { command: "ignored" }], ["start_build", { configuration: "other" }],
        ["read_log", { runId: "../other" }], ["read_log", { runId: randomUUID(), offset: -1 }],
        ["start_tests", { names: [] }]
    ])
    {
        await assert.rejects(invoke(client, name, args), /Input validation error/);
    }
    await assert.rejects(invoke(client, "run_status", { runId: randomUUID() }), /unknown_run/);
});

test("構成を確認してもファイルを生成せず、別 Project のキャッシュを上書きしない", t =>
{
    const repo = fixture(t);
    const runs = new Runs(null, repo);
    const info = runs.project_status("Release");
    assert.equal(info.configured, false);
    assert.equal(info.testPreset, "windows-vs2026-release");
    assert.equal(existsSync(join(repo, "out")), false);
    assert.throws(() => engine_inputs("unsafe", null, repo), /unknown_configuration/);
    mkdirSync(info.binaryDir, { recursive: true });
    writeFileSync(join(info.binaryDir, "CMakeCache.txt"), "CMAKE_HOME_DIRECTORY:INTERNAL=" + repo +
        "\r\nCUE_GAME_PROJECT:FILEPATH=" + info.sample.file + "\r\nBUILD_TESTING:BOOL=ON\r\n");
    assert.throws(() => build_command(runs.project_status("Debug")), /cache_conflict/);
    const same = engine_inputs("Development", info.sample.file, repo);
    assert.equal(same.testingEnabled, true);
    assert.deepEqual(build_command(same)[1].slice(-4), ["-Configuration", "Development", "-GameProject", info.sample.file]);
});

test("完全一致以外の試験名、重複、複数行を拒否する", () =>
{
    const cases = ["A", "B"];
    check_selection(["B"], cases);
    for (const names of [[], ["A", "A"], ["A|B"], [".*"], ["C"], ["A\nB"]])
    {
        assert.throws(() => check_selection(names, cases), /invalid_tests/);
    }
});

test("進捗と診断は成功判定から独立させ、古い診断の省略件数を返す", () =>
{
    const state = { kind: "build", diagnostics: [], omittedDiagnostics: 0, targetsReported: 0 };
    observe_line(state, "CueEditorHost.vcxproj -> Editor.exe");
    assert.equal(state.targetsReported, 1);
    assert.equal(state.phase, "build");
    for (let i = 0; i < 15; ++i)
    {
        observe_line(state, "Test.cpp(4): error C1000: 検証 " + i);
    }
    assert.equal(state.diagnostics.length, 12);
    assert.equal(state.omittedDiagnostics, 3);
    assert.match(state.diagnostics[0], /検証 3$/);
    const tests = { kind: "tests" };
    observe_line(tests, "  2/4 Test #4: B ... Passed");
    assert.equal(tests.testsReported, 2);
});

test("ログは日本語の文字境界でページ分割し、他のファイルは開かない", t =>
{
    const runs = new Runs(null, fixture(t));
    const id = randomUUID();
    const dir = join(runs.base, id);
    mkdirSync(dir, { recursive: true });
    writeFileSync(join(dir, "status.json"), "{}");
    const original = "日本語で検証😀\n".repeat(100);
    writeFileSync(join(dir, "run.log"), original);
    let text = "";
    let offset = 0;
    do
    {
        const page = runs.read_log(id, offset, 256);
        text += page.text;
        assert.ok(page.nextOffset > offset && page.nextOffset <= page.size);
        offset = page.nextOffset;
    } while (offset < Buffer.byteLength(original));
    assert.equal(text, original);
    assert.ok(original.endsWith(runs.read_log(id, undefined, 256).text));
    assert.throws(() => runs.read_log(id, offset + 1, 256), /invalid_offset/);
    assert.throws(() => runs.read_log("../", 0, 256), /invalid_run_id/);
});

test("JUnit の失敗・スキップ・未実行・別の試験を成功と区別する", async t =>
{
    const dir = fixture(t);
    const file = join(dir, "result.xml");
    const names = ["A", "B", "C"];
    writeFileSync(file, '<testsuite><testcase name="A" status="run" time="1.2"/>' +
        '<testcase name="B" status="run" time="0.4"><failure/></testcase>' +
        '<testcase name="C" status="notrun" time="0"><skipped/></testcase></testsuite>');
    const result = await test_results(dir, names);
    assert.equal(result.passed, 1);
    assert.deepEqual(result.cases.map(c => c.status), ["passed", "failed", "skipped"]);
    assert.equal((await test_results(dir, ["A", "B", "D"])).complete, false);
    writeFileSync(file, "<testsuite/>");
    assert.equal((await test_results(dir, names)).complete, false);
    writeFileSync(file, "<bad>");
    await assert.rejects(test_results(dir, names));
});

test("実際の CTest で1件を選択し、未指定試験を実行せず、失敗を保存する", async t =>
{
    const repo = fixture(t);
    const runs = new Runs(null, repo);
    const dir = runs.project_status("Debug").binaryDir;
    mkdirSync(dir, { recursive: true });
    writeFileSync(join(dir, "CMakeCache.txt"), "CMAKE_HOME_DIRECTORY:INTERNAL=" + repo + "\nBUILD_TESTING:BOOL=ON\n");
    writeFileSync(join(dir, "CTestTestfile.cmake"),
        'add_test(First "cmake" "-E" "true")\nadd_test(Second "cmake" "-E" "false")\n');
    assert.deepEqual(await runs.list("Debug"), ["First", "Second"]);
    await assert.rejects(runs.start("Debug", ["Absent"]), /invalid_tests/);
    assert.equal(runs.active(), null);
    for (const name of ["First", "Second"])
    {
        const { runId } = await runs.start("Debug", [name]);
        for (let i = 0; i < 200 && runs.active(); ++i)
        {
            await delay(100);
        }
        const state = runs.status(runId);
        assert.equal(state.status, name === "First" ? "succeeded" : "failed");
        assert.equal(state.results.complete, true);
        assert.equal(state.results.cases[0].name, name);
        assert.equal(state.results.cases[0].status, name === "First" ? "passed" : "failed");
        assert.equal(state.testsReported, 1);
    }
});

test("ビルド中は排他し、別の接続からもエラーと実行ログを復元できる", async t =>
{
    const repo = fixture(t);
    mkdirSync(join(repo, "scripts"));
    writeFileSync(join(repo, "scripts/codex_build.ps1"),
        "param($Configuration)\nStart-Sleep -Milliseconds 400\nWrite-Output 'Fixture: error C1234: 確認'\nexit 7\n");
    const runs = new Runs(null, repo);
    const { runId } = await runs.start("Debug");
    const reconnect = new Runs(null, repo);
    await assert.rejects(reconnect.start("Debug"), /busy/);
    await assert.rejects(reconnect.list("Debug"), /busy/);
    for (let i = 0; i < 150 && reconnect.active(); ++i)
    {
        await delay(100);
    }
    const end = reconnect.status(runId);
    assert.equal(end.status, "failed");
    assert.equal(end.exitCode, 7);
    assert.match(end.diagnostics.join(" "), /C1234/);
    assert.match(reconnect.read_log(runId, 0, 512).text, /確認/);
    assert.equal(reconnect.active(), null);
});
