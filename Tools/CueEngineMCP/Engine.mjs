import { execFile } from "node:child_process";
import { existsSync, readFileSync, statSync } from "node:fs";
import { dirname, extname, join, relative, resolve } from "node:path";
import { promisify } from "node:util";

const execute = promisify(execFile);
export const configurations = ["Debug", "Development", "Release"];
export const root = resolve(import.meta.dirname, "../..");

function read_json(file)
{
    return JSON.parse(readFileSync(file, "utf8").replace(/^\uFEFF/, ""));
}

// 未ビルドでも指定値を表示する。正式な検証とロードは既存の Project と CMake に任せる
function describe_project(file)
{
    const info = statSync(file);
    if (extname(file).toLowerCase() !== ".cueproj" || !info.isFile() || info.size > 65536)
    {
        throw new Error("project_invalid: 有効な .cueproj を指定してください");
    }
    const entries = readFileSync(file, "utf8").split(/\r?\n/).map(line => line.trim())
        .filter(line => !line.startsWith("#") && line.includes("="))
        .map(line => [line.slice(0, line.indexOf("=")).trim(), line.slice(line.indexOf("=") + 1).trim()]);
    const { projectId, name, formatVersion, engineVersion, gameTarget, scriptMode, contentRoot, startupScene } =
        Object.fromEntries(entries);
    const scene = startupScene && contentRoot ? resolve(dirname(file), contentRoot, startupScene) : null;
    return { file, projectId, name, formatVersion, engineVersion, gameTarget, scriptMode: scriptMode || "native-cpp",
        startupScene: scene };
}

// MCP からは構成だけを受け取る。Preset と出力先はリポジトリの定義に従う
export function engine_inputs(configuration, gameProject, repo = root)
{
    const presets = read_json(join(repo, "CMakePresets.json"));
    const build = presets.buildPresets.find(p => p.configuration === configuration);
    const test = presets.testPresets.find(p => p.configuration === configuration &&
        p.configurePreset === build?.configurePreset);
    const configure = presets.configurePresets.find(p => p.name === build?.configurePreset);
    if (!configurations.includes(configuration) || !build || !test || !configure)
    {
        throw new Error("unknown_configuration: 対応するビルド・テスト構成がありません");
    }
    const binaryDir = resolve(configure.binaryDir.replace(/\$\{sourceDir\}/g, repo)
        .replace(/\$\{presetName\}/g, configure.name));
    const cacheFile = join(binaryDir, "CMakeCache.txt");
    const cache = existsSync(cacheFile) ? readFileSync(cacheFile, "utf8") : "";
    const configuredRoot = cache.match(/^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$/m)?.[1];
    const cachedProject = cache.match(/^CUE_GAME_PROJECT:[^=]+=(.*)$/m)?.[1] || null;
    const projectFile = gameProject ? resolve(gameProject) : null;
    const matches = !cache || Boolean(configuredRoot && !relative(configuredRoot, repo) &&
        (!cachedProject || (projectFile && !relative(cachedProject, projectFile))));
    const binary = name => existsSync(join(binaryDir, "bin", configuration, name + ".exe"));
    return {
        repo, configuration, configurations, binaryDir, buildPreset: build.name, testPreset: test.name,
        version: read_json(join(repo, "Engine/Version.json")).version,
        project: projectFile ? describe_project(projectFile) : null,
        sample: describe_project(join(repo, "Samples/RotateCube/RotateCube.cueproj")),
        cachedProject, matches, configured: Boolean(configuredRoot), testingEnabled: /^BUILD_TESTING:BOOL=ON$/m.test(cache),
        binariesPresent: { editor: binary("CueEditorHost"), play: binary("CuePlayHost"), projectTool: binary("CueProjectTool") }
    };
}

export function build_command(inputs)
{
    if (!inputs.matches)
    {
        throw new Error("cache_conflict: 既存の CMake 設定と対象が異なります。project_status を確認してください");
    }
    const args = ["-NoProfile", "-NonInteractive", "-File", join(import.meta.dirname, "InvokeBuild.ps1"),
        "-Configuration", inputs.configuration];
    if (inputs.project)
    {
        args.push("-GameProject", inputs.project.file);
    }
    return ["pwsh", args];
}

export async function registered_tests(inputs)
{
    if (!inputs.configured || !inputs.testingEnabled)
    {
        throw new Error("tests_unavailable: 先にテストを有効にしてビルドしてください");
    }
    // ゲームを指定した直後は、ゲーム未指定時のテストを誤って実行しない
    if (!inputs.matches || Boolean(inputs.project) !== Boolean(inputs.cachedProject))
    {
        throw new Error("cache_conflict: 登録されたテストは指定の Project と一致しません");
    }
    const { stdout } = await execute("ctest", ["--preset", inputs.testPreset, "--show-only=json-v1"],
        { cwd: inputs.repo, windowsHide: true, timeout: 30000, maxBuffer: 16 * 1024 * 1024 });
    return JSON.parse(stdout).tests.map(test => test.name);
}

export function test_command(inputs, directory)
{
    return ["ctest", ["--preset", inputs.testPreset, "--tests-from-file", join(directory, "selection.txt"),
        "--no-tests=error", "--verbose", "--output-junit", join(directory, "result.xml")]];
}

// 試験名は登録済みの完全一致のみ。複数行や正規表現を通さない
export function check_selection(names, registered)
{
    const available = new Set(registered);
    if (!names.length || new Set(names).size !== names.length ||
        names.some(name => !available.has(name) || /[\r\n\0]/.test(name)))
    {
        throw new Error("invalid_tests: list_tests にある名前を重複なく指定してください");
    }
}

export async function test_results(directory, selection)
{
    const { stdout } = await execute("pwsh", ["-NoProfile", "-NonInteractive", "-File",
        join(import.meta.dirname, "ReadTestResults.ps1"), join(directory, "result.xml")],
        { windowsHide: true, timeout: 30000, maxBuffer: 1024 * 1024 });
    const cases = JSON.parse(stdout);
    const actual = new Set(cases.map(t => t.name));
    const complete = selection.length > 0 && selection.length === cases.length &&
        selection.every(name => actual.has(name));
    return { cases, complete, passed: cases.filter(t => t.status === "passed").length };
}
