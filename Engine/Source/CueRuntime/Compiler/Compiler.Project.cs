using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text.RegularExpressions;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace CueRuntime;

public sealed partial class Compiler
{
    private sealed record Input(string Source, string Target, string TypeId, string Name);

    // 変換単位は登録表全体。単一ファイルのツールも診断と生成処理を共用する
    public static void Compile(string source, string target, string typeId, string registration, string contract)
    {
        ConvertSources(new[] { new Input(source, target, typeId, registration) }, contract);
    }

    public static void CompileProject(string map, string outputDirectory, string contract)
    {
        var root = Path.GetDirectoryName(Path.GetFullPath(map));
        var rows = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (var line in File.ReadLines(map, Utf8))
        {
            var text = line.Trim();
            if (text.Length == 0 || text.StartsWith('#')) continue;
            var split = text.IndexOf('=');
            if (split < 1 || !rows.TryAdd(text[..split].Trim(), text[(split + 1)..].Trim()))
                throw new InvalidDataException("CueRuntime: invalid or duplicate script registration.");
        }
        var inputs = new List<Input>();
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var paths = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var (key, value) in rows.Where(p => p.Key.StartsWith("script.", StringComparison.Ordinal)))
        {
            var id = key["script.".Length..];
            var source = Path.GetFullPath(value, root);
            if (!rows.TryGetValue("registration." + id, out var name) ||
                !Regex.IsMatch(name, @"\A[A-Za-z][A-Za-z0-9_]*\z") || !names.Add(name) ||
                !paths.Add(source) || Path.IsPathRooted(value) || value.Split('/', '\\').Contains("..") ||
                !source.StartsWith(root + Path.DirectorySeparatorChar, StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException("CueRuntime: invalid source or registration for " + id);
            inputs.Add(new Input(source, Path.Combine(outputDirectory, "Script_" + name + ".cpp"), id, name));
        }
        if (rows.GetValueOrDefault("formatVersion") != "2" || rows.Count != 1 + inputs.Count * 2)
            throw new InvalidDataException("CueRuntime: expected paired v2 script registrations.");
        ConvertSources(inputs, contract);
    }

    // Roslyn のシンボルを正本にし、同名型・継承循環・未解決参照を生成より先に診断する
    private static void ConvertSources(IReadOnlyList<Input> inputs, string contract)
    {
        var options = new CSharpParseOptions(LanguageVersion.CSharp10);
        SyntaxTree Parse(string file) => CSharpSyntaxTree.ParseText(File.ReadAllText(file, Utf8), options, file);
        var trees = new List<SyntaxTree>();
        foreach (var input in inputs)
        {
            if (!input.Source.EndsWith(".cs", StringComparison.OrdinalIgnoreCase) ||
                !input.Target.EndsWith(".cpp", StringComparison.OrdinalIgnoreCase))
                throw new ArgumentException("CueRuntime expects a .cs source and a .cpp output.");
            var tree = Parse(input.Source);
            var directive = tree.GetCompilationUnitRoot().GetFirstDirective();
            if (directive != null) throw Error(directive, "プリプロセッサ指令は使用できません");
            trees.Add(tree);
        }
        trees.Add(Parse(contract));
        trees.AddRange(Directory.EnumerateFiles(Path.GetDirectoryName(contract), "Contract.*.cs")
            .OrderBy(p => p, StringComparer.Ordinal).Select(Parse));
        var compilation = CSharpCompilation.Create("CueGame", trees,
            new[] { MetadataReference.CreateFromFile(typeof(object).Assembly.Location) },
            new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary));
        var errors = compilation.GetDiagnostics().Where(d => d.Severity == DiagnosticSeverity.Error).Take(16).ToArray();
        if (errors.Length != 0)
            throw new InvalidDataException(string.Join(Environment.NewLine, errors.Select(e => e.ToString())));

        var outputs = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        for (var i = 0; i < inputs.Count; ++i)
        {
            var script = inputs[i];
            var compiler = new Compiler(compilation.GetSemanticModel(trees[i]), script.Source);
            outputs.Add(script.Target, compiler.Generate(trees[i].GetCompilationUnitRoot(), script.TypeId, script.Name));
        }
        Publish(outputs);
    }

    private ClassDeclarationSyntax FindScript(CompilationUnitSyntax root)
    {
        var scripts = root.DescendantNodes().OfType<ClassDeclarationSyntax>().Where(c =>
            model.GetDeclaredSymbol(c)?.BaseType?.ToDisplayString() == "Cue.Behaviour").ToArray();
        if (root.AttributeLists.Count != 0 || scripts.Length != 1 ||
            scripts[0].Parent is not (CompilationUnitSyntax or BaseNamespaceDeclarationSyntax))
            throw Error(root, "1 ファイルに 1 つの Behaviour を定義してください");
        return scripts[0];
    }

    // 全ファイルの変換後に差分だけを準備する。置換途中の失敗では旧ファイルを逆順で戻す
    private static void Publish(Dictionary<string, string> outputs)
    {
        var pending = new List<(string Target, string Temporary, string Backup)>();
        int applied = 0;
        try
        {
            foreach (var (target, text) in outputs)
            {
                string backup = null;
                var temporary = target + "." + Guid.NewGuid().ToString("N") + ".tmp";
                if (File.Exists(target))
                {
                    using var reader = new StreamReader(target, Utf8);
                    if (reader.ReadLine() != Marker)
                        throw new InvalidDataException("CueRuntime refuses to overwrite a non-generated source: " + target);
                    if (File.ReadAllText(target, Utf8) == text) continue;
                    backup = temporary + ".old";
                }
                Directory.CreateDirectory(Path.GetDirectoryName(target));
                pending.Add((target, temporary, backup));
                File.WriteAllText(temporary, text, Utf8);
            }
            foreach (var (target, temporary, backup) in pending)
            {
                if (backup == null) File.Move(temporary, target);
                else File.Replace(temporary, target, backup);
                ++applied;
            }
        }
        catch
        {
            for (int i = applied - 1; i >= 0; --i)
            {
                var entry = pending[i];
                if (entry.Backup == null) File.Delete(entry.Target);
                else File.Move(entry.Backup, entry.Target, true);
            }
            throw;
        }
        finally
        {
            foreach (var entry in pending) File.Delete(entry.Temporary);
        }
        foreach (var entry in pending)
            if (entry.Backup != null) File.Delete(entry.Backup);
    }
}
