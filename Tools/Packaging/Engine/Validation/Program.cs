using System.Text.Json;
using Cue.Hub;

namespace Cue.Packaging.Validation;

/// <summary>製品と同じ Service を使い、実パッケージを専用 Root に導入して CLI まで接続する</summary>
internal static class Program
{
    // 導入直後に検査し、起動やゲームのビルドで生成したファイルを同梱物と取り違えない
    private static void check_script_tools(string a_engineRoot)
    {
        var compiler = Path.Combine(a_engineRoot, "Engine", "Source", "CueRuntime", "Compiler");
        foreach (var name in new[] { "Compile.ps1", "Compiler.cs", "Contract.cs", "README.md" })
        {
            SafePaths.regular_file(Path.Combine(compiler, name));
        }
        var migration = Path.Combine(a_engineRoot, "Tools", "CueRuntimeMigration");
        foreach (var name in new[] { "Common.ps1", "Migrate.ps1", "Restore.ps1", "README.md" })
        {
            SafePaths.regular_file(Path.Combine(migration, name));
        }

        // 配布用の実行ファイルは Bin/Editor に置き、開発 PC の出力と中間ファイルは除く
        var bridge = Path.Combine(a_engineRoot, "Tools", "VisualStudioBridge");
        SafePaths.regular_file(Path.Combine(bridge, "VisualStudioBridge.csproj"));
        SafePaths.regular_file(Path.Combine(a_engineRoot, "Bin", "Editor", "VisualStudioBridge.exe"));
        foreach (var name in new[] { "bin", "obj" })
        {
            if (Directory.Exists(Path.Combine(bridge, name)))
            {
                throw new InvalidDataException($"Unexpected build output in SDK: Tools/VisualStudioBridge/{name}");
            }
        }
    }

    private static async Task<int> Main(string[] a_arguments)
    {
        try
        {
            if (a_arguments.Length is < 3 or > 4)
                throw new ArgumentException("Release directory, publisher public key, new test root, and optional --open-editor are required");
            var releaseDirectory = SafePaths.full(a_arguments[0]);
            var publicKey = File.ReadAllText(SafePaths.regular_file(a_arguments[1]));
            var root = SafePaths.full(a_arguments[2]);
            if (File.Exists(root) || Directory.Exists(root)) throw new IOException("Test root already exists");
            var openEditor = a_arguments.Length == 4 && a_arguments[3] == "--open-editor";
            if (a_arguments.Length == 4 && !openEditor) throw new ArgumentException("Unknown test option");
            var store = new HubStateStore(Path.Combine(root, "HubState"));
            store.update(state => state.EngineDirectory = Path.Combine(root, "Engines"));
            using var http = new HttpClient();
            var installer = new EngineInstallService(store, http, new PackageVerifier(publicKey));
            var manifest = File.ReadAllBytes(Path.Combine(releaseDirectory, "engine-release.json"));
            var signature = File.ReadAllText(Path.Combine(releaseDirectory, "engine-release.json.sig"));
            var verified = new PackageVerifier(publicKey).verify(manifest, signature);
            var progress = new Progress<InstallProgress>(value => Console.WriteLine(value.Message));
            var engine = await installer.install_local_async(Path.Combine(releaseDirectory, verified.PackageFileName),
                manifest, signature, progress, CancellationToken.None);
            check_script_tools(engine.Root);
            foreach (var font in new[] { "Inter-VariableFont_opsz,wght.ttf", "NotoSansJP-VariableFont_wght.ttf",
                "JetBrainsMono-VariableFont_wght.ttf", "MaterialSymbolsOutlined-VariableFont_FILL,GRAD,opsz,wght.ttf" })
            {
                SafePaths.regular_file(Path.Combine(engine.Root, "ThirdParty", "Fonts", font));
                SafePaths.regular_file(Path.Combine(Path.GetDirectoryName(engine.Editor)!, "EngineResources", "Fonts", font));
            }
            foreach (var license in new[] { "Inter-OFL.txt", "NotoSansJP-OFL.txt", "JetBrainsMono-OFL.txt",
                "MaterialSymbols-Apache-2.0.txt", "MaterialSymbols-Notice.txt", "HarfBuzz-MIT.txt",
                "FreeType-FTL.txt", "RecastNavigation-zlib.txt", "SQLite-PublicDomain.txt" })
                SafePaths.regular_file(Path.Combine(engine.Root, "Licenses", license));
            foreach (var library in new[] { "freetype.dll", "harfbuzz.dll" })
            {
                SafePaths.regular_file(Path.Combine(engine.Root, "Bin", "Editor", library));
            }
            SafePaths.regular_file(Path.Combine(engine.Root, "Bin", "Tools", "sqlite3.dll"));
            foreach (var sample in new[] { "RotateCube", "GameUI", "Navigation", "TriggerCrossing", "SpatialAudio", "Locomotion",
                                          "AnimationController", "NavigationLinks", "CameraAim", "PrefabPool", "TimelineFlight" })
            {
                var folder = Path.Combine(engine.Root, "Samples", sample);
                SafePaths.regular_file(Path.Combine(folder, sample + ".cueproj"));
                SafePaths.regular_file(Path.Combine(folder, "Source", "ScriptSources.cueide"));
                if (Directory.Exists(Path.Combine(folder, "Build")) || Directory.Exists(Path.Combine(folder, "Intermediate")))
                {
                    throw new InvalidDataException($"Unexpected sample build output: {sample}");
                }
            }
            // 新サンプルが Scene だけの複製になっていないことをインストール先で確認する
            var sampleRoot = Path.Combine(engine.Root, "Samples");
            var controllerContent = Path.Combine(sampleRoot, "AnimationController", "Content");
            SafePaths.regular_file(Directory.EnumerateFiles(Path.Combine(controllerContent, "Animation"), "*.cueanimcontroller").Single());
            SafePaths.regular_file(Path.Combine(controllerContent, "Materials", "Marker.cuemat"));
            SafePaths.regular_file(Path.Combine(controllerContent, "Models", "Marker.cuemodel"));
            SafePaths.regular_file(Path.Combine(sampleRoot, "NavigationLinks", "Content", "Scenes", "Annex.cuescene"));
            SafePaths.regular_file(Path.Combine(sampleRoot, "CameraAim", "Content", "Scenes", "Aim.cuescene"));
            SafePaths.regular_file(Path.Combine(sampleRoot, "PrefabPool", "Content", "Pod.cueprefab"));
            var flightContent = Path.Combine(sampleRoot, "TimelineFlight", "Content");
            SafePaths.regular_file(Path.Combine(flightContent, "Vanguard.cueprefab"));
            SafePaths.regular_file(Path.Combine(flightContent, "Sounds", "Air.wav"));
            SafePaths.regular_file(Path.Combine(flightContent, "Sounds", "Impact.wav"));
            var projects = new ProjectService(store);
            var cube = await projects.create_async(engine, Path.Combine(root, "RotateCube"), "Package Cube", "PackageCube",
                CancellationToken.None);
            var empty = await projects.create_async(engine, Path.Combine(root, "Empty3D"), "Empty Scene", "EmptyScene",
                CancellationToken.None);
            var validated = await projects.register_async(engine, cube.ProjectFile, CancellationToken.None);
            if (validated.ProjectId != cube.ProjectId || cube.ProjectId == empty.ProjectId)
                throw new InvalidDataException("Project identities were not preserved or regenerated");
            // 実 Native Editor と同じ共有 Lease がある間、削除操作を拒否する
            using (var lease = EngineLease.acquire(engine.LeaseId, false))
            {
                var refused = false;
                try { installer.uninstall(engine); }
                catch (IOException) { refused = true; }
                if (!refused) throw new InvalidOperationException("An Engine in use was removed");
            }
            var editorPid = openEditor ? await projects.open_async(engine, cube, CancellationToken.None) : 0;
            var result = new
            {
                schemaVersion = 1, engineRoot = engine.Root, engineVersion = engine.Version,
                engineBuildId = engine.BuildId, editor = engine.Editor, projectTool = engine.ProjectTool,
                projectFile = cube.ProjectFile, emptyProjectFile = empty.ProjectFile, editorPid,
                createdAndValidated = true, sharedLeaseBlockedRemoval = true
            };
            HubStateStore.atomic_write(Path.Combine(root, "result.json"), JsonSerializer.SerializeToUtf8Bytes(result, HubStateStore.JsonOptions));
            Console.WriteLine("Engine package installation, script tools, fonts, licenses, ProjectTool validation and use lease checks passed");
            return 0;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine(error);
            return 1;
        }
    }
}
